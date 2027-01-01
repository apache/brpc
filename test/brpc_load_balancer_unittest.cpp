// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.

// brpc - A framework to host and access services throughout Baidu.

// Date: Sun Jul 13 15:04:18 CST 2014

#include <sys/types.h>
#include <limits>
#include <map>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include "bthread/bthread.h"
#include "gperftools_helper.h"
#include "butil/compiler_specific.h"
#include "butil/containers/doubly_buffered_data.h"
#include "brpc/describable.h"
#include "brpc/socket.h"
#include "brpc/socket_map.h"
#include "brpc/global.h"
#include "brpc/details/load_balancer_with_naming.h"
#include "butil/strings/string_number_conversions.h"
#include "brpc/policy/weighted_round_robin_load_balancer.h"
#include "brpc/policy/round_robin_load_balancer.h"
#include "brpc/policy/weighted_randomized_load_balancer.h"
#include "brpc/policy/randomized_load_balancer.h"
#include "brpc/policy/locality_aware_load_balancer.h"
#include "brpc/policy/consistent_hashing_load_balancer.h"
#include "brpc/policy/hasher.h"
#include "echo.pb.h"
#include "brpc/channel.h"
#include "brpc/server.h"

namespace brpc {
DECLARE_int32(health_check_interval);
DECLARE_int64(detect_available_server_interval_ms);
namespace policy {
DECLARE_int32(chash_num_replicas);
DECLARE_bool(consistent_hashing_enable_server_tag);
DECLARE_int32(lalb_recv_queue_size);
extern uint32_t CRCHash32(const char *key, size_t len);
extern const char* GetHashName(uint32_t (*hasher)(const void* key, size_t len));
}}

namespace {
void initialize_random() {
    srand(time(0));
}
pthread_once_t initialize_random_control = PTHREAD_ONCE_INIT;

class LoadBalancerTest : public ::testing::Test{
protected:
    LoadBalancerTest(){
        pthread_once(&initialize_random_control, initialize_random);
    };
    virtual ~LoadBalancerTest(){};
    virtual void SetUp() {
    };
    virtual void TearDown() {
    };
};

class UserTLS {};

struct Foo {
    Foo() : x(0) {}
    int x;
};

bool AddN(Foo& f, int n) {
    f.x += n;
    return true;
}

void read_cb(const Foo& f) {
    ASSERT_EQ(0, f.x);
}

struct CallableObj {
    void operator()(const Foo& f) {
        ASSERT_EQ(0, f.x);
    }
};

template <typename DBD>
void test_doubly_buffered_data() {
    // test doubly_buffered_data TLS limits
    {
        std::cout << "current PTHREAD_KEYS_MAX: " << PTHREAD_KEYS_MAX << std::endl;
        DBD data[PTHREAD_KEYS_MAX + 1];
        typename DBD::ScopedPtr ptr;
        ASSERT_EQ(0, data[PTHREAD_KEYS_MAX].Read(&ptr));
        ASSERT_EQ(0, ptr->x);
    }

    DBD d;
    {
        typename DBD::ScopedPtr ptr;
        ASSERT_EQ(0, d.Read(&ptr));
        ASSERT_EQ(0, ptr->x);
    }
    {
        ASSERT_EQ(0, d.Read([](const Foo& f) {
            ASSERT_EQ(0, f.x);
        }));
        ASSERT_EQ(0, d.Read(read_cb));
        ASSERT_EQ(0, d.Read(CallableObj()));
        CallableObj co;
        ASSERT_EQ(0, d.Read(co));
    }
    {
        typename DBD::ScopedPtr ptr;
        ASSERT_EQ(0, d.Read(&ptr));
        ASSERT_EQ(0, ptr->x);
    }

    d.Modify(AddN, 10);
    d.Modify([](Foo& f, int n) -> size_t {
        f.x += n;
        return 1;
    }, 10);
    {
        typename DBD::ScopedPtr ptr;
        ASSERT_EQ(0, d.Read(&ptr));
        ASSERT_EQ(20, ptr->x);
    }
}

TEST_F(LoadBalancerTest, doubly_buffered_data) {
    test_doubly_buffered_data<butil::DoublyBufferedData<Foo>>();
    test_doubly_buffered_data<butil::DoublyBufferedData<Foo, butil::Void, false>>();
    test_doubly_buffered_data<butil::DoublyBufferedData<Foo, UserTLS, false>>();
    test_doubly_buffered_data<butil::DoublyBufferedData<Foo, butil::Void, true>>();
}

bool exitFlag = false;

template <typename DBD>
void* DBDBthread(void* arg) {
    auto d = static_cast<DBD*>(arg);
    while(!exitFlag){
        typename DBD::ScopedPtr ptr;
        d->Read(&ptr);

        // If DBD is DoublyBufferedData<T, TLS, false>, may cause deadlock.
        bthread_usleep(100 * 1000);
    }

    return nullptr;
}

template <typename DBD>
void DBDMultiBthread() {
    DBD d;
    d.Modify(AddN, 1);
    {
        typename DBD::ScopedPtr ptr;
        ASSERT_EQ(0, d.Read(&ptr));
        ASSERT_EQ(1, ptr->x);
    }

    bthread_t tids[10000];
    for (size_t i = 0; i < ARRAY_SIZE(tids); ++i) {
        ASSERT_EQ(0, bthread_start_urgent(&tids[i], nullptr, DBDBthread<DBD>, &d));
    }

    // Modify during reading.
    int64_t start = butil::cpuwide_time_ms();
    while (butil::cpuwide_time_ms() - start < 10 * 1000) {
        d.Modify(AddN, 1);
        typename DBD::ScopedPtr ptr;
        d.Read(&ptr);
        usleep(100 * 1000);
    }
    exitFlag = true;
    for (size_t i = 0; i < ARRAY_SIZE(tids); ++i) {
        ASSERT_EQ(0, bthread_join(tids[i], nullptr));
    }
}

// Deadlock, only for test.
// TEST_F(LoadBalancerTest, doubly_buffered_data_multi_bthread) {
//     DBDMultiBthread<butil::DoublyBufferedData<Foo>>();
//     DBDMultiBthread<butil::DoublyBufferedData<Foo, butil::Void, false>>();
// }

TEST_F(LoadBalancerTest, doubly_buffered_data_bthread_multi_bthread) {
    DBDMultiBthread<butil::DoublyBufferedData<Foo, butil::Void, true>>();
}


bool g_started = false;
bool g_stopped = false;
int g_prof_name_counter = 0;

using PerfMap = std::unordered_map<int, int>;

bool AddMapN(PerfMap& f, int n) {
    ++f[n];
    return true;
}

template<typename DBD>
struct BAIDU_CACHELINE_ALIGNMENT PerfArgs {
    DBD* dbd;
    int64_t counter;
    int64_t elapse_ns;
    bool ready;

    PerfArgs() : dbd(nullptr), counter(0), elapse_ns(0), ready(false) {}
};

template<typename DBD>
void* read_dbd(void* void_arg) {
    auto args = (PerfArgs<DBD>*)void_arg;
    args->ready = true;
    butil::Timer t;
    while (!g_stopped) {
        if (g_started) {
            break;
        }
        bthread_usleep(10);
    }
    t.start();
    while (!g_stopped) {
        {
            typename DBD::ScopedPtr ptr;
            args->dbd->Read(&ptr);
            // ptr->find(1);
        }
        ++args->counter;
    }
    t.stop();
    args->elapse_ns = t.n_elapsed();
    return nullptr;
}

template<typename DBD>
void PerfTest(int thread_num, bool modify_during_reading) {
    g_started = false;
    g_stopped = false;
    DBD dbd;
    for (int i = 0; i < 1024; ++i) {
        dbd.Modify(AddMapN, i);
    }
    pthread_t threads[thread_num];
    std::vector<PerfArgs<DBD>> args(thread_num);
    for (int i = 0; i < thread_num; ++i) {
        args[i].dbd = &dbd;
        ASSERT_EQ(0, pthread_create(&threads[i], nullptr, read_dbd<DBD>, &args[i]));
    }
    while (true) {
        bool all_ready = true;
        for (int i = 0; i < thread_num; ++i) {
            if (!args[i].ready) {
                all_ready = false;
                break;
            }
        }
        if (all_ready) {
            break;
        }
        usleep(1000);
    }
    g_started = true;
    char prof_name[32];
    snprintf(prof_name, sizeof(prof_name), "doubly_buffered_data_%d.prof", ++g_prof_name_counter);
    ProfilerStart(prof_name);
    int64_t run_ms = 5 * 1000;
    if (modify_during_reading) {
        int64_t start = butil::cpuwide_time_ms();
        int i = 1;
        while (butil::cpuwide_time_ms() - start < run_ms) {
            ASSERT_TRUE(dbd.Modify(AddMapN, i++));
            usleep(1000);
        }
    } else {
        usleep(run_ms * 1000);
    }
    ProfilerStop();
    g_stopped = true;
    int64_t wait_time = 0;
    int64_t count = 0;
    for (int i = 0; i < thread_num; ++i) {
        pthread_join(threads[i], nullptr);
        wait_time += args[i].elapse_ns;
        count += args[i].counter;
    }
    LOG(INFO) << butil::class_name<DBD>()
              << " thread_num=" << thread_num
              << " modify_during_reading=" << modify_during_reading
              << " count=" << count
              << " average_time=" << wait_time / (double)count
              << " qps=" << (double)count / wait_time * (1000 * 1000 * 1000);
}

TEST_F(LoadBalancerTest, dbd_performance) {
    int thread_num = 1;
    PerfTest<butil::DoublyBufferedData<PerfMap>>(thread_num, false);
    PerfTest<butil::DoublyBufferedData<PerfMap>>(thread_num, true);
    PerfTest<butil::DoublyBufferedData<PerfMap, butil::Void, true>>(thread_num, false);
    PerfTest<butil::DoublyBufferedData<PerfMap, butil::Void, true>>(thread_num, true);

    thread_num = 4;
    PerfTest<butil::DoublyBufferedData<PerfMap>>(thread_num, false);
    PerfTest<butil::DoublyBufferedData<PerfMap>>(thread_num, true);
    PerfTest<butil::DoublyBufferedData<PerfMap, butil::Void, true>>(thread_num, false);
    PerfTest<butil::DoublyBufferedData<PerfMap, butil::Void, true>>(thread_num, true);

    thread_num = 8;
    PerfTest<butil::DoublyBufferedData<PerfMap>>(thread_num, false);
    PerfTest<butil::DoublyBufferedData<PerfMap>>(thread_num, true);
    PerfTest<butil::DoublyBufferedData<PerfMap, butil::Void, true>>(thread_num, false);
    PerfTest<butil::DoublyBufferedData<PerfMap, butil::Void, true>>(thread_num, true);

    thread_num = 16;
    PerfTest<butil::DoublyBufferedData<PerfMap>>(thread_num, false);
    PerfTest<butil::DoublyBufferedData<PerfMap>>(thread_num, true);
    PerfTest<butil::DoublyBufferedData<PerfMap, butil::Void, true>>(thread_num, false);
    PerfTest<butil::DoublyBufferedData<PerfMap, butil::Void, true>>(thread_num, true);
}


typedef brpc::policy::LocalityAwareLoadBalancer LALB;

static void ValidateWeightTree(
    std::vector<LALB::ServerInfo> & weight_tree) {
    std::vector<int64_t> weight_sum;
    weight_sum.resize(weight_tree.size());
    for (ssize_t i = weight_tree.size() - 1; i >= 0; --i) {
        const size_t left_child = i * 2 + 1;
        const size_t right_child = i * 2 + 2;
        weight_sum[i] = weight_tree[i].weight->volatile_value();
        if (left_child < weight_sum.size()) {
            weight_sum[i] += weight_sum[left_child];
        }
        if (right_child < weight_sum.size()) {
            weight_sum[i] += weight_sum[right_child];
        }
    }
    for (size_t i = 0; i < weight_tree.size(); ++i) {
        const int64_t left = weight_tree[i].left->load(butil::memory_order_relaxed);
        size_t left_child = i * 2 + 1;
        if (left_child < weight_tree.size()) {
            ASSERT_EQ(weight_sum[left_child], left) << "i=" << i;
        } else {
            ASSERT_EQ(0, left);
        }
    }
}

static void ValidateLALB(LALB& lalb, size_t N) {
    LALB::Servers* d = lalb._db_servers._data;
    for (size_t R = 0; R < 2; ++R) {
        ASSERT_EQ(d[R].weight_tree.size(), N);
        ASSERT_EQ(d[R].server_map.size(), N);
    }
    ASSERT_EQ(lalb._left_weights.size(), N);
    int64_t total = 0;
    for (size_t i = 0; i < N; ++i) {
        ASSERT_EQ(d[0].weight_tree[i].server_id, d[1].weight_tree[i].server_id);
        ASSERT_EQ(d[0].weight_tree[i].weight, d[1].weight_tree[i].weight);
        for (size_t R = 0; R < 2; ++R) {
            ASSERT_EQ((int64_t*)d[R].weight_tree[i].left, &lalb._left_weights[i]);
            size_t* pindex = d[R].server_map.seek(d[R].weight_tree[i].server_id);
            ASSERT_TRUE(pindex != nullptr && *pindex == i);
        }
        total += d[0].weight_tree[i].weight->volatile_value();
    }
    ValidateWeightTree(d[0].weight_tree);
    ASSERT_EQ(total, lalb._total.load());
}

TEST_F(LoadBalancerTest, la_sanity) {
    LALB lalb;
    ASSERT_EQ(0, lalb._total.load());
    std::vector<brpc::ServerId> ids;
    const size_t N = 256;
    size_t cur_count = 0;

    for (int REP = 0; REP < 5; ++REP) {
        const size_t before_adding = cur_count;
        for (; cur_count < N; ++cur_count) {
            char addr[32];
            snprintf(addr, sizeof(addr), "192.168.1.%d:8080", (int)cur_count);
            butil::EndPoint dummy;
            ASSERT_EQ(0, str2endpoint(addr, &dummy));
            brpc::ServerId id(8888);
            brpc::SocketOptions options;
            options.remote_side = dummy;
            ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
            ids.push_back(id);
            ASSERT_TRUE(lalb.AddServer(id));
        }
        std::cout << "Added " << cur_count - before_adding << std::endl;
        ValidateLALB(lalb, cur_count);

        const size_t before_removal = cur_count;
        std::random_shuffle(ids.begin(), ids.end());
        for (size_t i = 0; i < N / 2; ++i) {
            const brpc::ServerId id = ids.back();
            ids.pop_back();
            --cur_count;
            ASSERT_TRUE(lalb.RemoveServer(id)) << "i=" << i;
            ASSERT_EQ(0, brpc::Socket::SetFailed(id.id));
        }
        std::cout << "Removed " << before_removal - cur_count << std::endl;
        ValidateLALB(lalb, cur_count);
    }
    
    for (size_t i = 0; i < ids.size(); ++i) {
        ASSERT_EQ(0, brpc::Socket::SetFailed(ids[i].id));
    }
}

typedef std::map<brpc::SocketId, int> CountMap;
volatile bool global_stop = false;

struct SelectArg {
    brpc::LoadBalancer *lb;
    uint32_t (*hash)(const void*, size_t);
};

void* select_server(void* arg) {
    SelectArg *sa = (SelectArg*)arg;
    brpc::LoadBalancer* c = sa->lb;
    brpc::SocketUniquePtr ptr;
    CountMap *selected_count = new CountMap;
    brpc::LoadBalancer::SelectIn in = { 0, false, false, 0u, nullptr };
    brpc::LoadBalancer::SelectOut out(&ptr);
    uint32_t rand_seed = rand();
    if (sa->hash) {
        uint32_t rd = ++rand_seed;
        in.has_request_code = true;
        in.request_code = sa->hash((const char *)&rd, sizeof(uint32_t));
    }
    int ret = 0;
    while (!global_stop && (ret = c->SelectServer(in, &out)) == 0) {
        if (sa->hash) {
            uint32_t rd = ++rand_seed;
            in.has_request_code = true;
            in.request_code = sa->hash((const char *)&rd, sizeof(uint32_t));
        }
        ++(*selected_count)[ptr->id()];
    }
    LOG_IF(INFO, ret != 0) << "select_server[" << pthread_self()
                            << "] quits before of " << berror(ret);
    return selected_count;
}

brpc::SocketId recycled_sockets[1024];
butil::atomic<size_t> nrecycle(0);
class SaveRecycle : public brpc::SocketUser {
    void BeforeRecycle(brpc::Socket* s) {
        recycled_sockets[nrecycle.fetch_add(1, butil::memory_order_relaxed)] = s->id();
        delete this;
    }
};

TEST_F(LoadBalancerTest, update_while_selection) {
    for (size_t round = 0; round < 5; ++round) {
        brpc::LoadBalancer* lb = nullptr;
        SelectArg sa = { nullptr, nullptr};
        bool is_lalb = false;
        if (round == 0) {
            lb = new brpc::policy::RoundRobinLoadBalancer;
        } else if (round == 1) {
            lb = new brpc::policy::RandomizedLoadBalancer;
        } else if (round == 2) {
            lb = new LALB;
            is_lalb = true;
        } else if (round == 3) {
            lb = new brpc::policy::WeightedRoundRobinLoadBalancer;
        } else {
            lb = new brpc::policy::ConsistentHashingLoadBalancer(brpc::policy::CONS_HASH_LB_MURMUR3);
            sa.hash = ::brpc::policy::MurmurHash32;
        }
        sa.lb = lb;

        // Accessing empty lb should result in error.
        brpc::SocketUniquePtr ptr;
        brpc::LoadBalancer::SelectIn in = { 0, false, true, 0, nullptr };
        brpc::LoadBalancer::SelectOut out(&ptr);
        ASSERT_EQ(ENODATA, lb->SelectServer(in, &out));

        nrecycle = 0;
        global_stop = false;
        pthread_t th[8];
        std::vector<brpc::ServerId> ids;
        brpc::SocketId wrr_sid_logoff = -1;
        for (int i = 0; i < 256; ++i) {
            char addr[32];
            snprintf(addr, sizeof(addr), "192.%d.1.%d:8080", i, i);
            butil::EndPoint dummy;
            ASSERT_EQ(0, str2endpoint(addr, &dummy));
            brpc::ServerId id(8888);
            if (3 == round) {
                if (i < 255) {
                    id.tag = "1";
                } else {
                    id.tag = "200000000";
                }
            }
            brpc::SocketOptions options;
            options.remote_side = dummy;
            options.user = new SaveRecycle;
            ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
            ids.push_back(id);
            ASSERT_TRUE(lb->AddServer(id));
            if (round == 3 && i == 255) {
                wrr_sid_logoff = id.id;
                // In case of wrr, set 255th socket with huge weight logoff.
                brpc::SocketUniquePtr ptr;
                ASSERT_EQ(0, brpc::Socket::Address(id.id, &ptr));
                ptr->SetLogOff();
            }
        }
        std::cout << "Time " << butil::class_name_str(*lb) << " ..." << std::endl;
        butil::Timer tm;
        tm.start();
        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            ASSERT_EQ(0, pthread_create(&th[i], nullptr, select_server, &sa));
        }
        std::vector<brpc::ServerId> removed;
        const size_t REP = 200;
        for (size_t k = 0; k < REP; ++k) {
            if (round != 3) {
                removed = ids;
            } else {
                removed.assign(ids.begin(), ids.begin() + 255);
            }
            std::random_shuffle(removed.begin(), removed.end());
            removed.pop_back();
            ASSERT_EQ(removed.size(), lb->RemoveServersInBatch(removed));
            ASSERT_EQ(removed.size(), lb->AddServersInBatch(removed));
            // // 1: Don't remove first server, otherwise select_server would quit.
            // for (size_t i = 1/*1*/; i < removed.size(); ++i) {
            //    ASSERT_TRUE(lb->RemoveServer(removed[i]));
            // }
            // for (size_t i = 1; i < removed.size(); ++i) {
            //    ASSERT_TRUE(lb->AddServer(removed[i]));
            // }
            if (is_lalb) {
                LALB* lalb = (LALB*)lb;
                ValidateLALB(*lalb, ids.size());
                ASSERT_GT(lalb->_total.load(), 0);
            }
        }
        global_stop = true;
        LOG(INFO) << "Stop all...";
        
        void* retval[ARRAY_SIZE(th)];
        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            ASSERT_EQ(0, pthread_join(th[i], &retval[i]));
        }
        tm.stop();
        
        CountMap total_count;
        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            CountMap* selected_count = (CountMap*)retval[i];
            size_t count = 0;
            for (CountMap::const_iterator it = selected_count->begin();
                 it != selected_count->end(); ++it) {
                total_count[it->first] += it->second;
                count += it->second;
            }
            delete selected_count;

            std::cout << "thread " << i << " selected "
                      << count * 1000000L / tm.u_elapsed() << " times/s"
                      << std::endl;
        }
        size_t id_num = ids.size();
        if (round == 3) {
            // Do not include the logoff socket.
            id_num -= 1;
        }
        ASSERT_EQ(id_num, total_count.size());
        for (size_t i = 0; i < id_num; ++i) {
            ASSERT_NE(0, total_count[ids[i].id]) << "i=" << i;
            std::cout << i << "=" << total_count[ids[i].id] << " ";
        }
        std::cout << std::endl;
        
        for (size_t i = 0; i < id_num; ++i) {
            ASSERT_EQ(0, brpc::Socket::SetFailed(ids[i].id));
        }
        ASSERT_EQ(ids.size(), nrecycle);
        brpc::SocketId id = -1;
        for (size_t i = 0; i < ids.size(); ++i) {
            id = recycled_sockets[i];
            if (id != wrr_sid_logoff) {
                ASSERT_EQ(1UL, total_count.erase(id));
            } else {
                ASSERT_EQ(0UL, total_count.erase(id));
            }
        }
        delete lb;
    }
}

TEST_F(LoadBalancerTest, fairness) {
    for (size_t round = 0; round < 6; ++round) {
        brpc::LoadBalancer* lb = nullptr;
        SelectArg sa = { nullptr, nullptr};
        if (round == 0) {
            lb = new brpc::policy::RoundRobinLoadBalancer;
        } else if (round == 1) {
            lb = new brpc::policy::RandomizedLoadBalancer;
        } else if (round == 2) {
            lb = new LALB;
        } else if (3 == round || 4 == round) {
            lb = new brpc::policy::WeightedRoundRobinLoadBalancer;
        } else {
            lb = new brpc::policy::ConsistentHashingLoadBalancer(brpc::policy::CONS_HASH_LB_MURMUR3);
            sa.hash = brpc::policy::MurmurHash32;
        }
        sa.lb = lb;
        
        std::string lb_name = butil::class_name_str(*lb);
        // Remove namespace
        size_t ns_pos = lb_name.find_last_of(':');
        if (ns_pos != std::string::npos) {
            lb_name = lb_name.substr(ns_pos + 1);
        }

        nrecycle = 0;
        global_stop = false;
        pthread_t th[8];
        std::vector<brpc::ServerId> ids;
        for (int i = 0; i < 256; ++i) {
            char addr[32];
            snprintf(addr, sizeof(addr), "192.168.1.%d:8080", i);
            butil::EndPoint dummy;
            ASSERT_EQ(0, str2endpoint(addr, &dummy));
            brpc::ServerId id(8888);
            if (3 == round) {
                id.tag = "100";
            } else if (4 == round) {
                if ( i % 50 == 0) {
                    id.tag = std::to_string(i*2 + butil::fast_rand_less_than(40) + 80); 
                } else {
                    id.tag = std::to_string(butil::fast_rand_less_than(40) + 80);
                }
            }
            brpc::SocketOptions options;
            options.remote_side = dummy;
            options.user = new SaveRecycle;
            ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
            ids.push_back(id);
            lb->AddServer(id);
        }

        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            ASSERT_EQ(0, pthread_create(&th[i], nullptr, select_server, &sa));
        }
        bthread_usleep(10000);
        ProfilerStart((lb_name + ".prof").c_str());
        bthread_usleep(300000);
        ProfilerStop();

        global_stop = true;
        
        CountMap total_count;
        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            void* retval;
            ASSERT_EQ(0, pthread_join(th[i], &retval));
            CountMap* selected_count = (CountMap*)retval;
            ASSERT_TRUE(selected_count);
            int first_count = 0;
            for (CountMap::const_iterator it = selected_count->begin();
                 it != selected_count->end(); ++it) {
                if (round == 0) {
                    if (first_count == 0) {
                        first_count = it->second;
                    } else {
                        // Load is not ensured to be fair inside each thread
                        // ASSERT_LE(abs(first_count - it->second), 1);
                    }
                }
                total_count[it->first] += it->second;
            }
            delete selected_count;
        }
        ASSERT_EQ(ids.size(), total_count.size());
        size_t count_sum = 0;
        size_t count_squared_sum = 0;
        std::cout << lb_name << ':' << '\n';

        if (round != 3 && round !=4) { 
            for (size_t i = 0; i < ids.size(); ++i) {
                size_t count = total_count[ids[i].id];
                ASSERT_NE(0ul, count) << "i=" << i;
                std::cout << i << '=' << count << ' ';
                count_sum += count;
                count_squared_sum += count * count;
            }  
 
            std::cout << '\n'
                      << ": average=" << count_sum/ids.size()
                      << " deviation=" << sqrt(count_squared_sum * ids.size() 
                          - count_sum * count_sum) / ids.size() << std::endl;
        } else { // for weighted round robin load balancer
            std::cout << "configured weight: " << std::endl;
            std::ostringstream os;
            brpc::DescribeOptions opt;
            lb->Describe(os, opt);
            std::cout << os.str() << std::endl;
            double scaling_count_sum = 0.0;
            double scaling_count_squared_sum = 0.0;
            for (size_t i = 0; i < ids.size(); ++i) {
                size_t count = total_count[ids[i].id];
                ASSERT_NE(0ul, count) << "i=" << i;
                std::cout << i << '=' << count << ' ';
                double scaling_count = static_cast<double>(count) / std::stoi(ids[i].tag);
                scaling_count_sum += scaling_count;
                scaling_count_squared_sum += scaling_count * scaling_count;
            }
            std::cout << '\n'
                      << ": scaling average=" << scaling_count_sum/ids.size()
                      << " scaling deviation=" << sqrt(scaling_count_squared_sum * ids.size() 
                          - scaling_count_sum * scaling_count_sum) / ids.size() << std::endl;
        }
        for (size_t i = 0; i < ids.size(); ++i) {
            ASSERT_EQ(0, brpc::Socket::SetFailed(ids[i].id));
        }
        ASSERT_EQ(ids.size(), nrecycle);
        for (size_t i = 0; i < ids.size(); ++i) {
            ASSERT_EQ(1UL, total_count.erase(recycled_sockets[i]));
        }
        delete lb;
    }
}

TEST_F(LoadBalancerTest, consistent_hashing) {
    ::brpc::policy::HashFunc hashs[::brpc::policy::CONS_HASH_LB_LAST] = {
            ::brpc::policy::MurmurHash32, 
            ::brpc::policy::MD5Hash32,
            ::brpc::policy::MD5Hash32
            // ::brpc::policy::CRCHash32 crc is a bad hash function in test
    };

    ::brpc::policy::ConsistentHashingLoadBalancerType hash_type[::brpc::policy::CONS_HASH_LB_LAST] = {
        ::brpc::policy::CONS_HASH_LB_MURMUR3,
        ::brpc::policy::CONS_HASH_LB_MD5,
        ::brpc::policy::CONS_HASH_LB_KETAMA
    };

    const char* servers[] = { 
            "10.92.115.19:8833", 
            "10.42.108.25:8833", 
            "10.36.150.32:8833", 
            "10.92.149.48:8833", 
            "10.42.122.201:8833",
            "[2408:871a:2100:3:0:ff:b025:348d]:8833",
            "unix:test.sock",
    };
    for (size_t round = 0; round < ARRAY_SIZE(hashs); ++round) {
        brpc::policy::ConsistentHashingLoadBalancer chlb(hash_type[round]);
        std::vector<brpc::ServerId> ids;
        std::vector<butil::EndPoint> addrs;
        for (int j = 0;j < 5; ++j) {
            for (size_t i = 0; i < ARRAY_SIZE(servers); ++i) {
                const char *addr = servers[i];
                //snprintf(addr, sizeof(addr), "192.168.1.%d:8080", i);
                butil::EndPoint dummy;
                ASSERT_EQ(0, str2endpoint(addr, &dummy));
                brpc::ServerId id(8888);
                brpc::SocketOptions options;
                options.remote_side = dummy;
                options.user = new SaveRecycle;
                ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
                ids.push_back(id);
                addrs.push_back(dummy);
                chlb.AddServer(id);
            }
        }
        std::cout << chlb;
        for (int i = 0; i < 5; ++i) {
            std::vector<brpc::ServerId> empty;
            chlb.AddServersInBatch(empty);
            chlb.RemoveServersInBatch(empty);
            std::cout << chlb;
        }
        const size_t SELECT_TIMES = 1000000;
        std::map<butil::EndPoint, size_t> times;
        brpc::SocketUniquePtr ptr;
        brpc::LoadBalancer::SelectIn in = { 0, false, false, 0u, nullptr };
        ::brpc::LoadBalancer::SelectOut out(&ptr);
        for (size_t i = 0; i < SELECT_TIMES; ++i) {
            in.has_request_code = true;
            in.request_code = hashs[round]((const char *)&i, sizeof(i));
            chlb.SelectServer(in, &out);
            ++times[ptr->remote_side()];
        }
        std::map<butil::EndPoint, double> load_map;
        chlb.GetLoads(&load_map);
        ASSERT_EQ(times.size(), load_map.size());
        double load_sum = 0;;
        double load_sqr_sum = 0;
        for (size_t i = 0; i < addrs.size(); ++i) {
            double normalized_load = 
                    (double)times[addrs[i]] / SELECT_TIMES / load_map[addrs[i]];
            std::cout << i << '=' << normalized_load << ' ';
            load_sum += normalized_load;
            load_sqr_sum += normalized_load * normalized_load;
        }
        std::cout << '\n';
        std::cout << "average_normalized_load=" << load_sum / addrs.size()
                  << " deviation=" 
                  << sqrt(load_sqr_sum * addrs.size() - load_sum * load_sum) / addrs.size()
                  << '\n';
        for (size_t i = 0; i < ids.size(); ++i) {
            ASSERT_EQ(0, brpc::Socket::SetFailed(ids[i].id));
        }
    }
}

TEST_F(LoadBalancerTest, consistent_hashing_replica_key_length) {
    GFLAGS_NAMESPACE::FlagSaver flags_saver;
    brpc::policy::FLAGS_chash_num_replicas = 100;
    brpc::SocketOptions options;
    ASSERT_EQ(0, butil::str2endpoint("127.0.0.1:8000", &options.remote_side));
    brpc::ServerId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
    const size_t prefix_size =
        std::string(butil::endpoint2str(options.remote_side).c_str()).size() + 3;
    const size_t tag_sizes[] = {
        0, 8, 254 - prefix_size, 255 - prefix_size, 256 - prefix_size, 4096
    };
    const brpc::policy::ConsistentHashingLoadBalancerType types[] = {
        brpc::policy::CONS_HASH_LB_MURMUR3,
        brpc::policy::CONS_HASH_LB_MD5,
        brpc::policy::CONS_HASH_LB_KETAMA
    };
    for (auto type : types) {
        SCOPED_TRACE(type);
        brpc::policy::FLAGS_consistent_hashing_enable_server_tag = true;
        brpc::policy::ConsistentHashingLoadBalancer lb(type);
        for (size_t tag_size : tag_sizes) {
            SCOPED_TRACE(tag_size);
            id.tag.assign(tag_size, 'x');
            // The two-digit replica indices use one more byte than "-0-".
            const bool fits = prefix_size + tag_size + 1 < 256;
            EXPECT_EQ(fits, lb.AddServer(id));
            if (fits) {
                EXPECT_TRUE(lb.RemoveServer(id));
            }
            brpc::SocketUniquePtr selected;
            brpc::LoadBalancer::SelectIn in = { 0, false, true, 0, nullptr };
            brpc::LoadBalancer::SelectOut out(&selected);
            // Even late truncation must not leave partial replicas on the ring.
            EXPECT_EQ(ENODATA, lb.SelectServer(in, &out));
        }

        brpc::ServerId valid = id;
        valid.tag = "valid";
        id.tag.assign(4096, 'x');
        std::vector<brpc::ServerId> servers = {id, valid};
        EXPECT_EQ(1u, lb.AddServersInBatch(servers));
        EXPECT_TRUE(lb.RemoveServer(valid));
        EXPECT_FALSE(lb.RemoveServer(id));

        // A long tag must not affect the key when tags are disabled.
        brpc::policy::FLAGS_consistent_hashing_enable_server_tag = false;
        EXPECT_TRUE(lb.AddServer(id));
        EXPECT_TRUE(lb.RemoveServer(id));
    }
    EXPECT_EQ(0, brpc::Socket::SetFailed(id.id));
}

TEST_F(LoadBalancerTest, weighted_round_robin) {
    const char* servers[] = { 
            "10.92.115.19:8831", 
            "10.42.108.25:8832", 
            "10.36.150.32:8833", 
            "10.36.150.32:8899", 
            "10.92.149.48:8834", 
            "10.42.122.201:8835",
            "10.42.122.202:8836"
    };
    std::string weight[] = {"3", "2", "7", "200000000", "1ab", "-1", "0"};
    std::map<butil::EndPoint, int> configed_weight;
    brpc::policy::WeightedRoundRobinLoadBalancer wrrlb;

    // Add server to selected list. The server with invalid weight will be skipped.
    for (size_t i = 0; i < ARRAY_SIZE(servers); ++i) {
        const char *addr = servers[i];
        butil::EndPoint dummy;
        ASSERT_EQ(0, str2endpoint(addr, &dummy));
        brpc::ServerId id(8888);
        brpc::SocketOptions options;
        options.remote_side = dummy;
        options.user = new SaveRecycle;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
        id.tag = weight[i];
        if (i == 3) {
            brpc::SocketUniquePtr ptr;
            ASSERT_EQ(0, brpc::Socket::Address(id.id, &ptr));
            ptr->SetLogOff();
        }
        if ( i < 4 ) {
            int weight_num = 0;
            ASSERT_TRUE(butil::StringToInt(weight[i], &weight_num));
            configed_weight[dummy] = weight_num;
            EXPECT_TRUE(wrrlb.AddServer(id));
        } else {
            EXPECT_FALSE(wrrlb.AddServer(id));
        }
    }

    // Select the best server according to weight configured.
    // There are 3 valid servers with weight 3, 2 and 7 respectively.
    // We run SelectServer for 12 times. The result number of each server selected should be
    // consistent with weight configured.
    std::map<butil::EndPoint, size_t> select_result;
    brpc::SocketUniquePtr ptr;
    brpc::LoadBalancer::SelectIn in = { 0, false, false, 0u, nullptr };
    brpc::LoadBalancer::SelectOut out(&ptr);
    int total_weight = 12;
    std::vector<butil::EndPoint> select_servers;
    for (int i = 0; i != total_weight; ++i) {
        EXPECT_EQ(0, wrrlb.SelectServer(in, &out));
        select_servers.emplace_back(ptr->remote_side());
        ++select_result[ptr->remote_side()];
    }
    
    for (const auto& s : select_servers) {
        std::cout << "1=" << s << ", ";
    } 
    std::cout << std::endl;   
    // Check whether selected result is consistent with expected.
    EXPECT_EQ((size_t)3, select_result.size());
    for (const auto& result : select_result) {
        std::cout << result.first << " result=" << result.second 
                  << " configured=" << configed_weight[result.first] << std::endl;
        EXPECT_EQ(result.second, (size_t)configed_weight[result.first]);
    }
}

TEST_F(LoadBalancerTest, weighted_round_robin_no_valid_server) {
    const char* servers[] = { 
            "10.92.115.19:8831", 
            "10.42.108.25:8832", 
            "10.36.150.32:8833" 
    };
    std::string weight[] = {"200000000", "2", "600000"};
    std::map<butil::EndPoint, int> configed_weight;
    brpc::policy::WeightedRoundRobinLoadBalancer wrrlb;
    brpc::ExcludedServers* exclude = brpc::ExcludedServers::Create(3);
    for (size_t i = 0; i < ARRAY_SIZE(servers); ++i) {
        const char *addr = servers[i];
        butil::EndPoint dummy;
        ASSERT_EQ(0, str2endpoint(addr, &dummy));
        brpc::ServerId id(8888);
        brpc::SocketOptions options;
        options.remote_side = dummy;
        id.tag = weight[i];
        if (i < 2) {
            // `user` is owned by the Socket; only allocate it when a Socket is
            // actually created, otherwise it would leak.
            options.user = new SaveRecycle;
            ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
        }
        EXPECT_TRUE(wrrlb.AddServer(id));
        if (i == 0) {
            exclude->Add(id.id);
        }
        if (i == 1) {
            brpc::SocketUniquePtr ptr;
            ASSERT_EQ(0, brpc::Socket::Address(id.id, &ptr));
            ptr->SetLogOff();
        }
    }
    // The first socket is excluded. The second socket is logfoff. 
    // The third socket is invalid. 
    brpc::SocketUniquePtr ptr;
    brpc::LoadBalancer::SelectIn in = { 0, false, false, 0u, exclude };
    brpc::LoadBalancer::SelectOut out(&ptr);
    EXPECT_EQ(EHOSTDOWN, wrrlb.SelectServer(in, &out));
    brpc::ExcludedServers::Destroy(exclude);
}

TEST_F(LoadBalancerTest, weighted_randomized) {
    const char* servers[] = {
        "10.92.115.19:8831",
        "10.42.108.25:8832",
        "10.36.150.31:8833",
        "10.36.150.32:8899",
        "10.92.149.48:8834",
        "10.42.122.201:8835",
        "10.42.122.202:8836"
    };
    std::string weight[] = {"3", "2", "5", "10", "1ab", "-1", "0"};
    std::map<butil::EndPoint, int> configed_weight;
    uint64_t configed_weight_sum = 0;
    brpc::policy::WeightedRandomizedLoadBalancer wrlb;
    size_t valid_weight_num = 4;

    std::vector<brpc::SocketId> ids;
    // Add server to selected list. The server with invalid weight will be skipped.
    for (size_t i = 0;  i < ARRAY_SIZE(servers); ++i) {
        const char *addr = servers[i];
        butil::EndPoint dummy;
        ASSERT_EQ(0, str2endpoint(addr, &dummy));
        brpc::ServerId id(8888);
        brpc::SocketOptions options;
        options.remote_side = dummy;
        options.user = new SaveRecycle;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
        ids.emplace_back(id.id);
        id.tag = weight[i];
        if (i < valid_weight_num) {
            int weight_num = 0;
            ASSERT_TRUE(butil::StringToInt(weight[i], &weight_num));
            configed_weight[dummy] = weight_num;
            configed_weight_sum += weight_num;
            EXPECT_TRUE(wrlb.AddServer(id));
        } else {
            EXPECT_FALSE(wrlb.AddServer(id));
        }
    }

    // Select the best server according to weight configured.
    // There are 4 valid servers with weight 3, 2, 5 and 10 respectively.
    // We run SelectServer for multiple times. The result number of each server selected should be
    // weight randomized with weight configured.
    std::map<butil::EndPoint, size_t> select_result;
    brpc::SocketUniquePtr ptr;
    brpc::LoadBalancer::SelectIn in = { 0, false, false, 0u, nullptr };
    brpc::LoadBalancer::SelectOut out(&ptr);
    int run_times = configed_weight_sum * 100;
    std::vector<butil::EndPoint> select_servers;
    for (int i = 0; i < run_times; ++i) {
        EXPECT_EQ(0, wrlb.SelectServer(in, &out));
        select_servers.emplace_back(ptr->remote_side());
        ++select_result[ptr->remote_side()];
    }

    for (const auto& server : select_servers) {
        std::cout << "weight randomized=" << server << ", ";
    }
    std::cout << std::endl;

    // Check whether selected result is weight with expected.
    EXPECT_EQ(valid_weight_num, select_result.size());
    std::cout << "configed_weight_sum=" << configed_weight_sum << " run_times=" << run_times << std::endl;
    for (const auto& result : select_result) {
        double actual_rate = result.second * 1.0 / run_times;
        double expect_rate = configed_weight[result.first] * 1.0 / configed_weight_sum;
        std::cout << result.first << " weight=" << configed_weight[result.first]
            << " select_times=" << result.second
            << " actual_rate=" << actual_rate << " expect_rate=" << expect_rate
            << " expect_rate/2=" << expect_rate/2 << " expect_rate*2=" << expect_rate*2
            << std::endl;
        // actual_rate >= expect_rate / 2
        ASSERT_GE(actual_rate, expect_rate / 2);
        // actual_rate <= expect_rate * 2
        ASSERT_LE(actual_rate, expect_rate * 2);
    }

    for (size_t i = 1; i < ids.size(); ++i) {
        brpc::Socket::SetFailed(ids[i]);
    }
    select_result.clear();
    for (int i = 0; i < run_times; ++i) {
        EXPECT_EQ(0, wrlb.SelectServer(in, &out));
        // The only choice is servers[0].
        ASSERT_STREQ(butil::endpoint2str(ptr->remote_side()).c_str(), servers[0]);
    }
}

TEST_F(LoadBalancerTest, weighted_randomized_equal_weight) {
    // With equal weights every server must get the same share of the traffic.
    // The tolerance of `weighted_randomized` above is +/-2x, which is too loose
    // to catch a single misplaced slot, so check the distribution tightly here.
    const char* servers[] = {
        "10.92.115.19:8831",
        "10.42.108.25:8832",
        "10.36.150.31:8833",
        "10.36.150.32:8899"
    };
    brpc::policy::WeightedRandomizedLoadBalancer wrlb;
    for (size_t i = 0; i < ARRAY_SIZE(servers); ++i) {
        butil::EndPoint dummy;
        ASSERT_EQ(0, str2endpoint(servers[i], &dummy));
        brpc::ServerId id(8888);
        brpc::SocketOptions options;
        options.remote_side = dummy;
        options.user = new SaveRecycle;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
        id.tag = "1";
        ASSERT_TRUE(wrlb.AddServer(id));
    }

    std::map<butil::EndPoint, size_t> select_result;
    brpc::SocketUniquePtr ptr;
    brpc::LoadBalancer::SelectIn in = { 0, false, false, 0u, nullptr };
    brpc::LoadBalancer::SelectOut out(&ptr);
    const int run_times = 40000;
    for (int i = 0; i < run_times; ++i) {
        ASSERT_EQ(0, wrlb.SelectServer(in, &out));
        ++select_result[ptr->remote_side()];
    }

    // Every server must be selected at least once, in particular the one added
    // last, which owns the largest prefix sum.
    ASSERT_EQ(ARRAY_SIZE(servers), select_result.size());
    const double expect_rate = 1.0 / ARRAY_SIZE(servers);
    for (const auto& result : select_result) {
        const double actual_rate = result.second * 1.0 / run_times;
        std::cout << result.first << " select_times=" << result.second
            << " actual_rate=" << actual_rate
            << " expect_rate=" << expect_rate << std::endl;
        // 0.9x ~ 1.1x of the expected rate. With n=40000 and p=0.25 the count has
        // sigma = sqrt(n*p*(1-p)) ~= 86.6, so the +-10% band is about 11 sigma
        // wide and a passing run is not luck.
        ASSERT_GE(actual_rate, expect_rate * 0.9);
        ASSERT_LE(actual_rate, expect_rate * 1.1);
    }
}

TEST_F(LoadBalancerTest, health_check_no_valid_server) {
    const char* servers[] = { 
            "10.92.115.19:8832", 
            "10.42.122.201:8833",
    };
    std::vector<brpc::LoadBalancer*> lbs;
    lbs.push_back(new brpc::policy::RoundRobinLoadBalancer);
    lbs.push_back(new brpc::policy::RandomizedLoadBalancer);
    lbs.push_back(new brpc::policy::WeightedRoundRobinLoadBalancer);

    for (int i = 0; i < (int)lbs.size(); ++i) {
        brpc::LoadBalancer* lb = lbs[i];
        std::vector<brpc::ServerId> ids;
        for (size_t i = 0; i < ARRAY_SIZE(servers); ++i) {
            butil::EndPoint dummy;
            ASSERT_EQ(0, str2endpoint(servers[i], &dummy));
            brpc::ServerId id(8888);
            brpc::SocketOptions options;
            options.remote_side = dummy;
            ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
            id.tag = "50";
            ids.push_back(id);
            lb->AddServer(id);
        }

        // Without setting anything, the lb should work fine
        for (int i = 0; i < 4; ++i) {
            brpc::SocketUniquePtr ptr;
            brpc::LoadBalancer::SelectIn in = { 0, false, false, 0u, nullptr };
            brpc::LoadBalancer::SelectOut out(&ptr);
            ASSERT_EQ(0, lb->SelectServer(in, &out));
        }

        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(ids[0].id, &ptr));
        ptr->_ninflight_app_health_check.store(1, butil::memory_order_relaxed);
        for (int i = 0; i < 4; ++i) {
            brpc::SocketUniquePtr ptr;
            brpc::LoadBalancer::SelectIn in = { 0, false, false, 0u, nullptr };
            brpc::LoadBalancer::SelectOut out(&ptr);
            ASSERT_EQ(0, lb->SelectServer(in, &out));
            // After putting server[0] into health check state, the only choice is servers[1]
            ASSERT_EQ(ptr->remote_side().port, 8833);
        }

        ASSERT_EQ(0, brpc::Socket::Address(ids[1].id, &ptr));
        ptr->_ninflight_app_health_check.store(1, butil::memory_order_relaxed);
        for (int i = 0; i < 4; ++i) {
            brpc::SocketUniquePtr ptr;
            brpc::LoadBalancer::SelectIn in = { 0, false, false, 0u, nullptr };
            brpc::LoadBalancer::SelectOut out(&ptr);
            // There is no server available
            ASSERT_EQ(EHOSTDOWN, lb->SelectServer(in, &out));
        }

        ASSERT_EQ(0, brpc::Socket::Address(ids[0].id, &ptr));
        ptr->_ninflight_app_health_check.store(0, butil::memory_order_relaxed);
        ASSERT_EQ(0, brpc::Socket::Address(ids[1].id, &ptr));
        ptr->_ninflight_app_health_check.store(0, butil::memory_order_relaxed);
        // After reset health check state, the lb should work fine
        bool get_server1 = false;
        bool get_server2 = false; 
        for (int i = 0; i < 20; ++i) {
            brpc::SocketUniquePtr ptr;
            brpc::LoadBalancer::SelectIn in = { 0, false, false, 0u, nullptr };
            brpc::LoadBalancer::SelectOut out(&ptr);
            ASSERT_EQ(0, lb->SelectServer(in, &out));
            if (ptr->remote_side().port == 8832) {
                get_server1 = true;
            } else {
                get_server2 = true;
            }
        }
        ASSERT_TRUE(get_server1 && get_server2);
        delete lb;
    }
}

TEST_F(LoadBalancerTest, revived_from_all_failed_sanity) {
    const char* servers[] = {
        "10.92.115.19:8832",
        "10.42.122.201:8833",
    };
    std::unique_ptr<brpc::LoadBalancer> lb;
    int rand = butil::fast_rand_less_than(2);
    if (rand == 0) {
        brpc::policy::RandomizedLoadBalancer rlb;
        lb.reset(rlb.New("min_working_instances=2 hold_seconds=2"));
    } else if (rand == 1) {
        brpc::policy::RoundRobinLoadBalancer rrlb;
        lb.reset(rrlb.New("min_working_instances=2 hold_seconds=2"));
    }
    brpc::SocketUniquePtr ptr[2];
    for (size_t i = 0; i < ARRAY_SIZE(servers); ++i) {
        butil::EndPoint dummy;
        ASSERT_EQ(0, str2endpoint(servers[i], &dummy));
        brpc::SocketOptions options;
        options.remote_side = dummy;
        brpc::ServerId id(8888);
        id.tag = "50";
        ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
        ASSERT_EQ(0, brpc::Socket::Address(id.id, &ptr[i]));
        lb->AddServer(id);
    }
    brpc::SocketUniquePtr sptr;
    brpc::LoadBalancer::SelectIn in = { 0, false, true, 0u, nullptr };
    brpc::LoadBalancer::SelectOut out(&sptr);
    ASSERT_EQ(0, lb->SelectServer(in, &out));

    ptr[0]->SetFailed();
    ptr[1]->SetFailed();
    ASSERT_EQ(EHOSTDOWN, lb->SelectServer(in, &out));
    // should reject all request since there is no available server
    for (int i = 0; i < 10; ++i) {
        ASSERT_EQ(brpc::EREJECT, lb->SelectServer(in, &out));
    }
    {
        brpc::SocketUniquePtr dummy_ptr;
        ASSERT_EQ(1, brpc::Socket::AddressFailedAsWell(ptr[0]->id(), &dummy_ptr));
        dummy_ptr->Revive(2);
    }
    bthread_usleep(brpc::FLAGS_detect_available_server_interval_ms * 1000);
    // After one server is revived, the reject rate should be ~50%.
    // This is a statistical assertion, so use a large number of
    // samples to make the fluctuation negligible, otherwise it may
    // flake. With n samples and p=0.5, the std of (num_ereject - num_ok)
    // is sqrt(n); allowing a deviation of 20% of n keeps the test
    // meaningful (~45%-55%) while making a false failure practically
    // impossible (>6 sigma).
    int num_ereject = 0;
    int num_ok = 0;
    int num_sample = 1000;
    for (int i = 0; i < num_sample; ++i) {
        int rc = lb->SelectServer(in, &out);
        if (rc == brpc::EREJECT) {
            num_ereject++;
        } else if (rc == 0) {
            num_ok++;
        } else {
            ASSERT_TRUE(false);
        }
    }
    ASSERT_LT(abs(num_ereject - num_ok), num_sample / 5);
    bthread_usleep((2000 /* hold_seconds */ + 10) * 1000);

    // After enough waiting time, traffic should be sent to all available servers.
    for (int i = 0; i < 10; ++i) {
        ASSERT_EQ(0, lb->SelectServer(in, &out));
    }
}

#ifndef BUTIL_USE_ASAN
class EchoServiceImpl : public test::EchoService {
public:
    EchoServiceImpl()
        : _num_request(0) {}
    virtual ~EchoServiceImpl() {}
    virtual void Echo(google::protobuf::RpcController* cntl_base,
                      const test::EchoRequest* req,
                      test::EchoResponse* res,
                      google::protobuf::Closure* done) {
        //brpc::Controller* cntl =
        //        static_cast<brpc::Controller*>(cntl_base);
        brpc::ClosureGuard done_guard(done);
        int p = _num_request.fetch_add(1, butil::memory_order_relaxed);
        // concurrency in normal case is 50
        if (p < 70) {
            bthread_usleep(100 * 1000);
            _num_request.fetch_sub(1, butil::memory_order_relaxed);
            res->set_message("OK");
        } else {
            _num_request.fetch_sub(1, butil::memory_order_relaxed);
            bthread_usleep(1000 * 1000);
        }
        return;
    }

    butil::atomic<int> _num_request;
};

butil::atomic<int32_t> num_failed(0);
butil::atomic<int32_t> num_reject(0);

class Done : public google::protobuf::Closure {
public:
    void Run() {
        if (cntl.Failed()) {
            num_failed.fetch_add(1, butil::memory_order_relaxed);
            if (cntl.ErrorCode() == brpc::EREJECT) {
                num_reject.fetch_add(1, butil::memory_order_relaxed);
            }
        }
        delete this;
    }
    brpc::Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
};

TEST_F(LoadBalancerTest, invalid_lb_params) {
    const char* lb_algo[] = { "random:mi_working_instances=2 hold_seconds=2",
                              "rr:min_working_instances=2 hold_secon=2" };
    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = "http";
    ASSERT_EQ(channel.Init("list://127.0.0.1:7777 50, 127.0.0.1:7778 50",
                           lb_algo[butil::fast_rand_less_than(ARRAY_SIZE(lb_algo))],
                           &options), -1);
}

TEST_F(LoadBalancerTest, revived_from_all_failed_intergrated) {
    GFLAGS_NAMESPACE::SetCommandLineOption("circuit_breaker_short_window_size", "20");
    GFLAGS_NAMESPACE::SetCommandLineOption("circuit_breaker_short_window_error_percent", "30");
    // Those two lines force the interval of first hc to 3s
    GFLAGS_NAMESPACE::SetCommandLineOption("circuit_breaker_max_isolation_duration_ms", "3000");
    GFLAGS_NAMESPACE::SetCommandLineOption("circuit_breaker_min_isolation_duration_ms", "3000");

    const char* lb_algo[] = { "random:min_working_instances=2 hold_seconds=2",
                              "rr:min_working_instances=2 hold_seconds=2" };
    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = "http";
    options.timeout_ms = 300;
    options.enable_circuit_breaker = true;
    // Disable retry to make health check happen one by one
    options.max_retry = 0;
    ASSERT_EQ(channel.Init("list://127.0.0.1:7777 50, 127.0.0.1:7778 50",
                           lb_algo[butil::fast_rand_less_than(ARRAY_SIZE(lb_algo))],
                           &options), 0);
    test::EchoRequest req;
    req.set_message("123");
    test::EchoResponse res;
    test::EchoService_Stub stub(&channel);
    {
        // trigger one server to health check
        brpc::Controller cntl;
        stub.Echo(&cntl, &req, &res, nullptr);
    }
    // This sleep make one server revived 700ms earlier than the other server, which
    // can make the server down again if no request limit policy are applied here.
    bthread_usleep(700000);
    {
        // trigger the other server to health check
        brpc::Controller cntl;
        stub.Echo(&cntl, &req, &res, nullptr);
    }

    butil::EndPoint point(butil::IP_ANY, 7777);
    EchoServiceImpl service;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(point, nullptr));

    butil::EndPoint point2(butil::IP_ANY, 7778);
    EchoServiceImpl service2;
    brpc::Server server2;
    ASSERT_EQ(0, server2.AddService(&service2, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server2.Start(point2, nullptr));
    
    int64_t start_ms = butil::cpuwide_time_ms();
    while ((butil::cpuwide_time_ms() - start_ms) < 3500) {
        Done* done = new Done;
        done->req.set_message("123");
        stub.Echo(&done->cntl, &done->req, &done->res, done);
        bthread_usleep(1000);
    }
    // All error code should be equal to EREJECT, except when the situation
    // all servers are down, the very first call that trigger recovering would
    // fail with EHOSTDOWN instead of EREJECT. This is where the number 1 comes
    // in following ASSERT.
    ASSERT_TRUE(num_failed.load(butil::memory_order_relaxed) -
            num_reject.load(butil::memory_order_relaxed) == 1);
    num_failed.store(0, butil::memory_order_relaxed);

    // should recover now
    for (int i = 0; i < 1000; ++i) {
        Done* done = new Done;
        done->req.set_message("123");
        stub.Echo(&done->cntl, &done->req, &done->res, done);
        bthread_usleep(1000);
    }
    bthread_usleep(500000 /* sleep longer than timeout of channel */);
    ASSERT_EQ(0, num_failed.load(butil::memory_order_relaxed));
}
#endif // BUTIL_USE_ASAN

// Regression for #3268's incomplete migration of LocalityAwareLoadBalancer.
//
// #3268 switched `LocalityAwareLoadBalancer::Weight::Update::end_time_us` and
// `LocalityAwareLoadBalancer::Describe::now` to `butil::cpuwide_time_us()`
// while every caller that supplies `CallInfo::begin_time_us` (the RPC entry
// in `Channel::CallMethod` and the retry sites in
// `Controller::OnVersionedRPCReturned`) still uses `butil::gettimeofday_us()`.
// The resulting time-source mismatch makes
//
//     latency = end_time_us - ci.begin_time_us
//             = cpuwide_now - wallclock_begin
//             ~= -1.7e15 us  (huge negative)
//
// trigger the
//
//     if (latency <= 0) { /* time skews, ignore the sample */ return 0; }
//
// short-circuit on every call. `_time_q` never accumulates samples,
// `_avg_latency` stays at 0, and locality-aware weight feedback is silently
// disabled. Visible downstream symptom: cold-start `list://` channels with
// `lb=la` and 2 backends occasionally fail RPCs with `EHOSTDOWN`
// ("Fail to select server") on retry even when one backend is healthy.
//
// This commit reverts the LA side of #3268, so `Weight::Update` and
// `Describe` once again use `butil::gettimeofday_us()` to match every
// existing caller of `CallInfo::begin_time_us`.
//
// The test below runs entirely against `LocalityAwareLoadBalancer` (no
// Server / Channel is involved), so it is hermetic. It supplies a
// gettimeofday-based `begin_time_us` (matching what `Channel::CallMethod`
// passes today) and asserts that the LB records a positive `_avg_latency`,
// rather than tripping the time-skew short-circuit.
TEST_F(LoadBalancerTest, la_records_latency_with_consistent_time_source) {
    LALB lalb;
    char addr[] = "192.168.1.1:8080";
    butil::EndPoint dummy;
    ASSERT_EQ(0, str2endpoint(addr, &dummy));
    brpc::ServerId id(8888);
    brpc::SocketOptions options;
    options.remote_side = dummy;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id.id));
    ASSERT_TRUE(lalb.AddServer(id));

    auto avg_latency = [&]() -> int64_t {
        std::ostringstream os;
        brpc::DescribeOptions opts;
        opts.verbose = true;
        lalb.Describe(os, opts);
        const std::string s = os.str();
        const size_t p = s.find("avg_latency=");
        if (p == std::string::npos) return -1;
        return strtoll(s.c_str() + p + strlen("avg_latency="), nullptr, 10);
    };

    // Drive a few "RPCs": pick a server, sleep ~2ms, feed back. begin_time_us
    // comes from gettimeofday_us(), matching what Channel::CallMethod and the
    // retry sites in Controller::OnVersionedRPCReturned pass on every RPC.
    for (int i = 0; i < 8; ++i) {
        const int64_t begin_us = butil::gettimeofday_us();
        brpc::SocketUniquePtr ptr;
        brpc::LoadBalancer::SelectIn in = { begin_us, true, false, 0u, nullptr };
        brpc::LoadBalancer::SelectOut out(&ptr);
        ASSERT_EQ(0, lalb.SelectServer(in, &out));
        bthread_usleep(2000);
        brpc::LoadBalancer::CallInfo ci = { begin_us, id.id, 0, nullptr };
        lalb.Feedback(ci);
    }

    // _avg_latency must reflect actual elapsed time. If this is 0, either
    // Weight::Update::end_time_us was changed away from gettimeofday_us
    // again (re-introducing the time-source mismatch) or some caller of
    // CallInfo::begin_time_us drifted to a different clock domain.
    EXPECT_GT(avg_latency(), 0);

    ASSERT_EQ(0, brpc::Socket::SetFailed(id.id));
}

TEST_F(LoadBalancerTest, la_recv_queue_size_flag) {
    GFLAGS_NAMESPACE::FlagSaver flags_saver;
    std::string value;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption("lalb_recv_queue_size", &value));
    EXPECT_EQ("128", value);

    // Capacities below 2 cannot form a sliding window interval, and values
    // above 65536 are rejected to bound per-node sample queue memory.
    EXPECT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption("lalb_recv_queue_size", "-1").empty());
    EXPECT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption("lalb_recv_queue_size", "0").empty());
    EXPECT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption("lalb_recv_queue_size", "1").empty());
    EXPECT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption("lalb_recv_queue_size", "65537").empty());
    EXPECT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption("lalb_recv_queue_size", "2147483647").empty());
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption("lalb_recv_queue_size", &value));
    EXPECT_EQ("128", value);

    auto get_weight = [](LALB& lb, brpc::SocketId sid) -> LALB::Weight* {
        LALB::Servers* d = lb._db_servers._data;
        size_t* pindex = d[0].server_map.seek(sid);
        if (pindex == nullptr) {
            return nullptr;
        }
        return d[0].weight_tree[*pindex].weight;
    };

    auto create_server = [](const char* addr, brpc::ServerId* id) {
        butil::EndPoint ep;
        ASSERT_EQ(0, str2endpoint(addr, &ep));
        *id = brpc::ServerId(8888);
        brpc::SocketOptions options;
        options.remote_side = ep;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id->id));
    };

    // Flag changes apply only to newly created node weights.
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption("lalb_recv_queue_size", "16").empty());
    LALB lalb;
    brpc::ServerId id1;
    create_server("192.168.1.10:8080", &id1);
    ASSERT_TRUE(lalb.AddServer(id1));
    LALB::Weight* w1 = get_weight(lalb, id1.id);
    ASSERT_NE(nullptr, w1);
    EXPECT_EQ(16u, w1->_time_q.capacity());

    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption("lalb_recv_queue_size", "32").empty());
    brpc::ServerId id2;
    create_server("192.168.1.11:8080", &id2);
    ASSERT_TRUE(lalb.AddServer(id2));
    LALB::Weight* w2 = get_weight(lalb, id2.id);
    ASSERT_NE(nullptr, w2);
    EXPECT_EQ(16u, w1->_time_q.capacity());
    EXPECT_EQ(32u, w2->_time_q.capacity());
    ASSERT_EQ(0, brpc::Socket::SetFailed(id1.id));
    ASSERT_EQ(0, brpc::Socket::SetFailed(id2.id));

    // Direct C++ assignments bypassing the validator are clamped to [2, 65536].
    brpc::policy::FLAGS_lalb_recv_queue_size = -1;
    brpc::ServerId id_clamped;
    create_server("192.168.1.14:8080", &id_clamped);
    ASSERT_TRUE(lalb.AddServer(id_clamped));
    LALB::Weight* w_clamped = get_weight(lalb, id_clamped.id);
    ASSERT_NE(nullptr, w_clamped);
    EXPECT_EQ(2u, w_clamped->_time_q.capacity());
    ASSERT_EQ(0, brpc::Socket::SetFailed(id_clamped.id));

    brpc::policy::FLAGS_lalb_recv_queue_size = std::numeric_limits<int32_t>::max();
    brpc::ServerId id_clamped_max;
    create_server("192.168.1.15:8080", &id_clamped_max);
    ASSERT_TRUE(lalb.AddServer(id_clamped_max));
    LALB::Weight* w_clamped_max = get_weight(lalb, id_clamped_max.id);
    ASSERT_NE(nullptr, w_clamped_max);
    EXPECT_EQ(65536u, w_clamped_max->_time_q.capacity());
    ASSERT_EQ(0, brpc::Socket::SetFailed(id_clamped_max.id));

    // Minimum valid capacity (2) keeps only the latest two samples.
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption("lalb_recv_queue_size", "2").empty());
    LALB lalb_small;
    brpc::ServerId id_small;
    create_server("192.168.1.12:8080", &id_small);
    ASSERT_TRUE(lalb_small.AddServer(id_small));
    LALB::Weight* w_small = get_weight(lalb_small, id_small.id);
    ASSERT_NE(nullptr, w_small);
    EXPECT_EQ(2u, w_small->_time_q.capacity());

    auto send_sample = [](LALB& lb, brpc::SocketId sid, int64_t simulated_latency_us) {
        const int64_t begin_us = butil::gettimeofday_us() - simulated_latency_us;
        brpc::SocketUniquePtr ptr;
        brpc::LoadBalancer::SelectIn in = { begin_us, true, false, 0u, nullptr };
        brpc::LoadBalancer::SelectOut out(&ptr);
        ASSERT_EQ(0, lb.SelectServer(in, &out));
        brpc::LoadBalancer::CallInfo ci = { begin_us, sid, 0, nullptr };
        lb.Feedback(ci);
    };

    send_sample(lalb_small, id_small.id, 200000);
    bthread_usleep(2000);
    send_sample(lalb_small, id_small.id, 200000);
    EXPECT_EQ(2u, w_small->_time_q.size());
    EXPECT_GE(w_small->_avg_latency, 180000);

    bthread_usleep(2000);
    send_sample(lalb_small, id_small.id, 1000);
    EXPECT_EQ(2u, w_small->_time_q.size());
    EXPECT_GT(w_small->_avg_latency, 0);
    EXPECT_LT(w_small->_avg_latency, 100000);
    ASSERT_EQ(0, brpc::Socket::SetFailed(id_small.id));

    // Capacities >= 18290 must not wrap uint64 in scaled_qps on LP64.
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption("lalb_recv_queue_size", "20000").empty());
    LALB lalb_large;
    brpc::ServerId id_large;
    create_server("192.168.1.13:8080", &id_large);
    ASSERT_TRUE(lalb_large.AddServer(id_large));
    LALB::Weight* w_large = get_weight(lalb_large, id_large.id);
    ASSERT_NE(nullptr, w_large);
    const int64_t weight_scale = w_large->volatile_value();
    ASSERT_EQ(20000u, w_large->_time_q.capacity());

    for (int i = 0; i < 19999; ++i) {
        send_sample(lalb_large, id_large.id, 1000);
    }
    bthread_usleep(1000);
    send_sample(lalb_large, id_large.id, 1000);
    ASSERT_EQ(20000u, w_large->_time_q.size());
    const int64_t elapse_us =
        w_large->_time_q.bottom()->end_time_us - w_large->_time_q.top()->end_time_us;
    ASSERT_GT(elapse_us, 0);
    ASSERT_GT(w_large->_avg_latency, 0);
    const double expected_base_weight =
        static_cast<double>(20000 - 1) * 1000000.0 * weight_scale /
        elapse_us / w_large->_avg_latency;
    EXPECT_NEAR(static_cast<double>(w_large->_base_weight),
                expected_base_weight,
                expected_base_weight * 0.05 + 1.0);

    // Weight::Describe must compute QPS in double so full queues above 4294
    // samples do not wrap 32-bit size_t * 1000000 on ILP32.
    {
        std::ostringstream desc;
        const int64_t describe_now_us = w_large->_time_q.top()->end_time_us + 1000000L;
        w_large->Describe(desc, describe_now_us);
        const std::string desc_str = desc.str();
        const size_t qps_pos = desc_str.find("expected_qps=");
        ASSERT_NE(std::string::npos, qps_pos);
        const double reported_qps =
            strtod(desc_str.c_str() + qps_pos + strlen("expected_qps="), nullptr);
        EXPECT_NEAR(19999.0, reported_qps, 0.5);
    }

    // With capacity 20000, elapse_us <= 2, and avg_latency == 1, base weight
    // saturates to the current per-node cap (INT64_MAX / 256 for <= 128 nodes).
    const int64_t max_weight_128 = std::numeric_limits<int64_t>::max() / 256;
    auto saturate_node = [&](LALB& lb, brpc::SocketId sid, int64_t expected_cap) {
        LALB::Weight* w = get_weight(lb, sid);
        ASSERT_NE(nullptr, w);
        const size_t cap = w->_time_q.capacity();
        ASSERT_GE(cap, 1024u);
        while (!w->_time_q.empty()) {
            w->_time_q.pop();
        }
        for (size_t i = 0; i + 1 < cap; ++i) {
            LALB::TimeInfo ti = { static_cast<int64_t>(i + 1), 0 };
            w->_time_q.push(ti);
        }
        int64_t elapse = 0;
        for (int attempt = 0; attempt < 32; ++attempt) {
            if (w->_time_q.size() == cap) {
                ASSERT_TRUE(w->_time_q.pop_bottom());
                w->_time_q.bottom()->latency_sum = static_cast<int64_t>(cap - 1);
            }
            const int64_t now_us = butil::gettimeofday_us();
            w->_time_q.top()->end_time_us = now_us - 1;
            const int64_t begin_us = now_us - 1;
            w->_begin_time_count = 1;
            w->_begin_time_sum = begin_us;
            brpc::LoadBalancer::CallInfo ci = { begin_us, sid, 0, nullptr };
            lb.Feedback(ci);
            elapse = w->_time_q.bottom()->end_time_us - w->_time_q.top()->end_time_us;
            if (elapse >= 1 && elapse <= 20 && w->_avg_latency == 1) {
                break;
            }
        }
        ASSERT_GE(elapse, 1);
        ASSERT_LE(elapse, 20);
        ASSERT_EQ(cap, w->_time_q.size());
        ASSERT_EQ(1, w->_avg_latency);
        EXPECT_EQ(expected_cap, w->_base_weight);
        EXPECT_EQ(expected_cap, w->_weight);
    };
    saturate_node(lalb_large, id_large.id, max_weight_128);
    ASSERT_EQ(0, brpc::Socket::SetFailed(id_large.id));

    // Growing past the 128- and 256-node bounds dynamically lowers _max_weight
    // and clamps existing saturated nodes so _total and parent left weights
    // remain positive and exact.
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption("lalb_recv_queue_size", "1024").empty());
    LALB lalb_sat;
    std::vector<brpc::ServerId> sat_ids;
    sat_ids.reserve(257);
    auto make_sat_server = [&](size_t idx) -> brpc::ServerId {
        char addr[32];
        snprintf(addr, sizeof(addr), "192.168.%u.%u:8080",
                 static_cast<unsigned>(idx / 250 + 2),
                 static_cast<unsigned>(idx % 250 + 1));
        brpc::ServerId id;
        create_server(addr, &id);
        return id;
    };
    for (size_t i = 0; i < 128; ++i) {
        brpc::ServerId id = make_sat_server(i);
        ASSERT_TRUE(lalb_sat.AddServer(id));
        sat_ids.push_back(id);
        saturate_node(lalb_sat, id.id, max_weight_128);
    }
    EXPECT_EQ(128u, lalb_sat._weight_tree_bound);
    EXPECT_EQ(max_weight_128, lalb_sat._max_weight.load());
    EXPECT_EQ(max_weight_128 * 128, lalb_sat._total.load());
    ValidateLALB(lalb_sat, 128);

    // Adding the 129th server crosses INITIAL_WEIGHT_TREE_SIZE (128), doubles
    // the bound to 256, and clamps all 128 existing saturated nodes.
    const int64_t max_weight_256 = std::numeric_limits<int64_t>::max() / 512;
    {
        brpc::ServerId id129 = make_sat_server(128);
        ASSERT_TRUE(lalb_sat.AddServer(id129));
        sat_ids.push_back(id129);
        EXPECT_EQ(256u, lalb_sat._weight_tree_bound);
        EXPECT_EQ(max_weight_256, lalb_sat._max_weight.load());
        for (size_t i = 0; i < 128; ++i) {
            LALB::Weight* w = get_weight(lalb_sat, sat_ids[i].id);
            ASSERT_NE(nullptr, w);
            EXPECT_EQ(max_weight_256, w->_base_weight);
            EXPECT_EQ(max_weight_256, w->_weight);
        }
        saturate_node(lalb_sat, id129.id, max_weight_256);
    }
    EXPECT_EQ(max_weight_256 * 129, lalb_sat._total.load());
    EXPECT_GT(lalb_sat._total.load(), 0);
    ValidateLALB(lalb_sat, 129);
    {
        brpc::SocketUniquePtr ptr;
        const int64_t begin_us = butil::gettimeofday_us();
        brpc::LoadBalancer::SelectIn in = { begin_us, true, false, 0u, nullptr };
        brpc::LoadBalancer::SelectOut out(&ptr);
        EXPECT_EQ(0, lalb_sat.SelectServer(in, &out));
        ASSERT_TRUE(out.need_feedback);
        brpc::LoadBalancer::CallInfo ci = { begin_us, ptr->id(), 0, nullptr };
        lalb_sat.Feedback(ci);
        saturate_node(lalb_sat, ptr->id(), max_weight_256);
    }

    // Batch-adding 128 more servers (257 total) crosses 256 and scales the cap
    // down again without breaking tree accounting or selection.
    const int64_t max_weight_512 = std::numeric_limits<int64_t>::max() / 1024;
    std::vector<brpc::ServerId> batch_ids;
    batch_ids.reserve(128);
    for (size_t i = 129; i < 257; ++i) {
        batch_ids.push_back(make_sat_server(i));
    }
    ASSERT_EQ(batch_ids.size(), lalb_sat.AddServersInBatch(batch_ids));
    sat_ids.insert(sat_ids.end(), batch_ids.begin(), batch_ids.end());
    EXPECT_EQ(512u, lalb_sat._weight_tree_bound);
    EXPECT_EQ(max_weight_512, lalb_sat._max_weight.load());
    for (size_t i = 129; i < 257; ++i) {
        saturate_node(lalb_sat, sat_ids[i].id, max_weight_512);
    }
    EXPECT_EQ(max_weight_512 * 257, lalb_sat._total.load());
    EXPECT_GT(lalb_sat._total.load(), 0);
    ValidateLALB(lalb_sat, 257);
    {
        brpc::SocketUniquePtr ptr;
        const int64_t begin_us = butil::gettimeofday_us();
        brpc::LoadBalancer::SelectIn in = { begin_us, true, false, 0u, nullptr };
        brpc::LoadBalancer::SelectOut out(&ptr);
        EXPECT_EQ(0, lalb_sat.SelectServer(in, &out));
        ASSERT_TRUE(out.need_feedback);
        brpc::LoadBalancer::CallInfo ci = { begin_us, ptr->id(), 0, nullptr };
        lalb_sat.Feedback(ci);
        saturate_node(lalb_sat, ptr->id(), max_weight_512);
    }
    // Removing a non-tail saturated server keeps tree sums exact.
    ASSERT_TRUE(lalb_sat.RemoveServer(sat_ids[0]));
    ValidateLALB(lalb_sat, 256);
    for (size_t i = 0; i < sat_ids.size(); ++i) {
        ASSERT_EQ(0, brpc::Socket::SetFailed(sat_ids[i].id));
    }

    // ResetWeight must not overflow signed int64_t when punishing a huge base
    // weight with in-flight delay, and must honor max_weight even if
    // FLAGS_min_weight exceeds it.
    {
        const int64_t huge_base = std::numeric_limits<int64_t>::max() / 2;
        LALB::Weight w(huge_base);
        w._avg_latency = 2;  // punish_latency = floor(2 * 1.5) = 3
        w._begin_time_count = 1;
        w._begin_time_sum = 1000;
        const double saved_ratio = brpc::policy::FLAGS_punish_inflight_ratio;
        brpc::policy::FLAGS_punish_inflight_ratio = 1.5;
        w.ResetWeight(0, 1004);  // inflight_delay = 4
        const double expected = static_cast<double>(huge_base) * 3.0 / 4.0;
        EXPECT_NEAR(static_cast<double>(w._weight), expected, 1024.0);
        w.ResetWeight(0, 1003);  // inflight_delay == punish_latency == 3
        EXPECT_EQ(huge_base, w._weight);
        // punish_latency <= 0 with inflight_delay == 0 must not divide by zero.
        w._avg_latency = 1;
        brpc::policy::FLAGS_punish_inflight_ratio = 0.5;  // punish_latency = 0
        w.ResetWeight(0, 1000);  // inflight_delay = 0
        EXPECT_EQ(brpc::policy::FLAGS_min_weight, w._weight);
        // Explicit max_weight bounds the result even below FLAGS_min_weight.
        w.ResetWeight(0, 1000, 10);
        EXPECT_EQ(10, w._weight);
        brpc::policy::FLAGS_punish_inflight_ratio = saved_ratio;
    }

    // Allocation failure falls back to the embedded 2-slot buffer without
    // hitting DCHECK or dereferencing a null buffer on Feedback().
    LALB lalb_oom;
    brpc::ServerId id_oom;
    create_server("192.168.1.16:8080", &id_oom);
    ASSERT_TRUE(lalb_oom.AddServer(id_oom));
    LALB::Weight* w_oom = get_weight(lalb_oom, id_oom.id);
    ASSERT_NE(nullptr, w_oom);
    w_oom->SetTimeQueueStorage(nullptr, 128);
    EXPECT_TRUE(w_oom->_time_q.initialized());
    EXPECT_EQ(2u, w_oom->_time_q.capacity());
    send_sample(lalb_oom, id_oom.id, 100000);
    bthread_usleep(2000);
    send_sample(lalb_oom, id_oom.id, 100000);
    EXPECT_EQ(2u, w_oom->_time_q.size());
    EXPECT_GT(w_oom->_avg_latency, 0);
    bthread_usleep(2000);
    send_sample(lalb_oom, id_oom.id, 1000);
    EXPECT_EQ(2u, w_oom->_time_q.size());
    EXPECT_LT(w_oom->_avg_latency, 50000);
    ASSERT_EQ(0, brpc::Socket::SetFailed(id_oom.id));
}

TEST_F(LoadBalancerTest, la_selection_too_long) {
    brpc::GlobalInitializeOrDie();
    brpc::LoadBalancerWithNaming lb;
    CHECK_EQ(0, lb.Init("list://127.0.0.1:8888", "la", nullptr, nullptr)); 
    char addr[] = "127.0.0.1:8888";
    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint(addr, &ep));
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::SocketMapFind(brpc::SocketMapKey(ep), &id));
    ASSERT_EQ(0, brpc::Socket::SetFailed(id));
    brpc::LoadBalancer::SelectIn in = { 0, false, false, 0u, nullptr };
    brpc::SocketUniquePtr ptr;
    brpc::LoadBalancer::SelectOut out(&ptr);
    ASSERT_EQ(EHOSTDOWN, lb.SelectServer(in, &out));
}

} //namespace
