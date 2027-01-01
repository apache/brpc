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


#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include "butil/atomicops.h"
#include "butil/macros.h"
#include "butil/string_printf.h"
#include "butil/time.h"
#include "brpc/channel.h"
#include "brpc/controller.h"
#include "brpc/excluded_servers.h"
#include "brpc/global.h"
#include "brpc/load_balancer.h"
#include "brpc/policy/hrw_load_balancer.h"
#include "brpc/policy/maglev_load_balancer.h"
#include "brpc/policy/weighted_hashing.h"
#include "brpc/selective_channel.h"
#include "brpc/server.h"
#include "brpc/socket.h"
#include "echo.pb.h"

namespace brpc {
namespace policy {
DECLARE_uint32(maglev_table_size);
}
}

namespace {

struct LBDeleter {
    void operator()(brpc::LoadBalancer* lb) const { lb->Destroy(); }
};
typedef std::unique_ptr<brpc::LoadBalancer, LBDeleter> LBPtr;

LBPtr NewLB(const std::string& name, const char* params = "") {
    if (name == "c_maglev") {
        return LBPtr(brpc::policy::MaglevLoadBalancer().New(params));
    }
    return LBPtr(brpc::policy::HRWLoadBalancer().New(params));
}

int Select(brpc::LoadBalancer* lb, uint64_t code, brpc::SocketUniquePtr* ptr,
           const brpc::ExcludedServers* excluded = nullptr) {
    brpc::LoadBalancer::SelectIn in = { 0, false, true, code, excluded };
    brpc::LoadBalancer::SelectOut out(ptr);
    return lb->SelectServer(in, &out);
}

// Selected address of each request_code in [0, nkey).
std::vector<butil::EndPoint> SelectAll(brpc::LoadBalancer* lb, size_t nkey) {
    std::vector<butil::EndPoint> result(nkey);
    for (size_t i = 0; i < nkey; ++i) {
        brpc::SocketUniquePtr ptr;
        EXPECT_EQ(0, Select(lb, i, &ptr));
        if (ptr) {
            result[i] = ptr->remote_side();
        }
    }
    return result;
}

std::string DescribeLB(brpc::LoadBalancer* lb) {
    std::ostringstream os;
    brpc::DescribeOptions options;
    options.verbose = true;
    lb->Describe(os, options);
    return os.str();
}

class WeightedHashingTest : public ::testing::TestWithParam<const char*> {
protected:
    void TearDown() override {
        for (const brpc::SocketId id : _sockets) {
            brpc::Socket::SetFailed(id);
        }
    }

    // The address is determined by `index'.
    brpc::ServerId CreateServer(int index, const std::string& tag = "") {
        return CreateServer(butil::string_printf(
            "10.0.%d.%d:8000", index / 250, index % 250), tag);
    }

    brpc::ServerId CreateServer(const std::string& addr,
                                const std::string& tag) {
        brpc::SocketOptions options;
        EXPECT_EQ(0, butil::str2endpoint(addr.c_str(), &options.remote_side));
        brpc::ServerId id;
        EXPECT_EQ(0, brpc::Socket::Create(options, &id.id));
        id.tag = tag;
        _sockets.push_back(id.id);
        return id;
    }

    std::vector<brpc::ServerId> CreateServers(int n, const std::string& tag) {
        std::vector<brpc::ServerId> ids;
        for (int i = 0; i < n; ++i) {
            ids.push_back(CreateServer(i, tag));
        }
        return ids;
    }

    GFLAGS_NAMESPACE::FlagSaver _flag_saver;
    std::vector<brpc::SocketId> _sockets;
};

INSTANTIATE_TEST_SUITE_P(AllPolicies, WeightedHashingTest,
                         ::testing::Values("c_maglev", "c_hrw"));

TEST_P(WeightedHashingTest, add_and_remove_servers) {
    LBPtr lb = NewLB(GetParam());
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(ENODATA, Select(lb.get(), 1, &ptr));

    const std::vector<brpc::ServerId> ids = CreateServers(3, "64");
    ASSERT_TRUE(lb->AddServer(ids[0]));
    ASSERT_FALSE(lb->AddServer(ids[0]));
    ASSERT_EQ(0, Select(lb.get(), 1, &ptr));
    ASSERT_EQ(ids[0].id, ptr->id());
    // ids[0] was added already.
    ASSERT_EQ(2u, lb->AddServersInBatch(ids));

    ASSERT_TRUE(lb->RemoveServer(ids[0]));
    ASSERT_FALSE(lb->RemoveServer(ids[0]));
    ASSERT_EQ(2u, lb->RemoveServersInBatch(ids));
    ASSERT_EQ(0u, lb->RemoveServersInBatch(ids));
}

TEST_P(WeightedHashingTest, change_weights) {
    const size_t NKEY = 20000;
    LBPtr lb = NewLB(GetParam());
    LBPtr expected_lb = NewLB(GetParam());
    const std::vector<brpc::ServerId> ids = CreateServers(20, "64");
    ASSERT_EQ(20u, lb->AddServersInBatch(ids));

    // The naming service removes servers with old weights before adding them
    // with new ones.
    const std::vector<brpc::ServerId> old_ids(ids.begin(), ids.begin() + 5);
    std::vector<brpc::ServerId> new_ids;
    for (int i = 0; i < 5; ++i) {
        new_ids.push_back(CreateServer(i, i % 2 ? "58" : "70"));
    }
    ASSERT_EQ(5u, lb->RemoveServersInBatch(old_ids));
    ASSERT_EQ(5u, lb->AddServersInBatch(new_ids));

    // Same as adding servers with new weights at first.
    std::vector<brpc::ServerId> final_ids(ids.begin() + 5, ids.end());
    final_ids.insert(final_ids.end(), new_ids.begin(), new_ids.end());
    ASSERT_EQ(20u, expected_lb->AddServersInBatch(final_ids));
    ASSERT_EQ(SelectAll(expected_lb.get(), NKEY), SelectAll(lb.get(), NKEY));
}

TEST_P(WeightedHashingTest, remove_servers) {
    LBPtr lb = NewLB(GetParam());
    const std::vector<brpc::ServerId> ids = CreateServers(3, "64");
    ASSERT_EQ(3u, lb->AddServersInBatch(ids));
    ASSERT_TRUE(lb->RemoveServer(ids[0]));
    brpc::SocketUniquePtr ptr;
    for (int i = 0; i < 1000; ++i) {
        ASSERT_EQ(0, Select(lb.get(), i, &ptr));
        ASSERT_NE(ids[0].id, ptr->id());
    }
    ASSERT_EQ(2u, lb->RemoveServersInBatch(ids));
    ASSERT_EQ(ENODATA, Select(lb.get(), 1, &ptr));
}

TEST_P(WeightedHashingTest, all_servers_are_gone) {
    LBPtr lb = NewLB(GetParam());
    const std::vector<brpc::ServerId> ids = CreateServers(3, "64");
    ASSERT_EQ(3u, lb->AddServersInBatch(ids));
    for (const brpc::ServerId& id : ids) {
        ASSERT_EQ(0, brpc::Socket::SetFailed(id.id));
    }
    // Error codes are same with other load balancers: servers are unavailable
    // or there are no servers.
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(EHOSTDOWN, Select(lb.get(), 1, &ptr));
    ASSERT_EQ(3u, lb->RemoveServersInBatch(ids));
    ASSERT_EQ(ENODATA, Select(lb.get(), 1, &ptr));
    // Recover after servers are added.
    const brpc::ServerId id = CreateServer(5, "64");
    ASSERT_TRUE(lb->AddServer(id));
    ASSERT_EQ(0, Select(lb.get(), 1, &ptr));
    ASSERT_EQ(id.id, ptr->id());
}

TEST_P(WeightedHashingTest, request_code_is_required) {
    LBPtr lb = NewLB(GetParam());
    ASSERT_TRUE(lb->AddServer(CreateServer(0)));
    brpc::SocketUniquePtr ptr;
    brpc::LoadBalancer::SelectIn in = { 0, false, false, 0, nullptr };
    brpc::LoadBalancer::SelectOut out(&ptr);
    ASSERT_EQ(EINVAL, lb->SelectServer(in, &out));
}

TEST_P(WeightedHashingTest, invalid_weights) {
    LBPtr lb = NewLB(GetParam());
    for (const char* tag : { "0", "-1", "1ab", "99999999999" }) {
        SCOPED_TRACE(tag);
        ASSERT_FALSE(lb->AddServer(CreateServer(0, tag)));
    }
    ASSERT_TRUE(lb->AddServer(CreateServer(1, "")));
    ASSERT_TRUE(lb->AddServer(CreateServer(2, "4294967295")));

    brpc::FLAGS_default_weight_of_wlb = 1;
    ASSERT_TRUE(lb->AddServer(CreateServer(3, "1ab")));
}

TEST_P(WeightedHashingTest, default_weight_applies_to_empty_tag) {
    brpc::FLAGS_default_weight_of_wlb = 64;
    LBPtr lb = NewLB(GetParam());
    const brpc::ServerId no_weight = CreateServer(0, "");
    ASSERT_TRUE(lb->AddServer(no_weight));
    ASSERT_TRUE(lb->AddServer(CreateServer(1, "64")));
    int count = 0;
    for (int i = 0; i < 10000; ++i) {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, Select(lb.get(), i, &ptr));
        count += (ptr->id() == no_weight.id);
    }
    ASSERT_NEAR(5000, count, 300);
}

TEST_P(WeightedHashingTest, traffic_follows_weights) {
    LBPtr lb = NewLB(GetParam());
    const int N = 600;
    std::map<butil::EndPoint, int> weights;
    std::map<int, double> weight_sums;
    std::vector<brpc::ServerId> ids;
    double weight_sum = 0;
    for (int i = 0; i < N; ++i) {
        const int weight = (i % 10 != 0 ? 64 : (i % 20 != 0 ? 32 : 8));
        ids.push_back(CreateServer(i, std::to_string(weight)));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(ids.back().id, &ptr));
        weights[ptr->remote_side()] = weight;
        weight_sums[weight] += weight;
        weight_sum += weight;
    }
    ASSERT_EQ((size_t)N, lb->AddServersInBatch(ids));

    const size_t NKEY = 500000;
    std::map<int, size_t> counts;
    std::map<butil::EndPoint, size_t> server_counts;
    for (const butil::EndPoint& addr : SelectAll(lb.get(), NKEY)) {
        ++counts[weights[addr]];
        ++server_counts[addr];
    }
    ASSERT_EQ((size_t)N, server_counts.size());
    for (const auto& item : weight_sums) {
        const double expected = NKEY * item.second / weight_sum;
        EXPECT_NEAR(1.0, counts[item.first] / expected, 0.06)
            << "weight=" << item.first;
    }
}

TEST_P(WeightedHashingTest, same_result_in_all_clients) {
    // Clients have different SocketId and may get servers in different order.
    const int N = 50;
    LBPtr lb1 = NewLB(GetParam());
    LBPtr lb2 = NewLB(GetParam());
    std::vector<brpc::ServerId> ids;
    for (int i = 0; i < N; ++i) {
        ids.push_back(CreateServer(i, std::to_string(i % 3 + 1)));
    }
    ASSERT_EQ((size_t)N, lb1->AddServersInBatch(ids));
    for (int i = N; i >= 0; --i) {
        ASSERT_TRUE(lb2->AddServer(CreateServer(i, std::to_string(i % 3 + 1))));
    }
    // Different until the extra server is removed.
    ASSERT_NE(SelectAll(lb1.get(), 10000), SelectAll(lb2.get(), 10000));
    ASSERT_TRUE(lb2->RemoveServer(brpc::ServerId(_sockets[N])));
    ASSERT_EQ(SelectAll(lb1.get(), 10000), SelectAll(lb2.get(), 10000));
}

TEST_P(WeightedHashingTest, few_keys_move_on_changes) {
    const bool minimal = (std::string(GetParam()) == "c_hrw");
    const size_t NKEY = 200000;
    LBPtr lb = NewLB(GetParam());
    const std::vector<brpc::ServerId> ids = CreateServers(600, "64");
    ASSERT_EQ(600u, lb->AddServersInBatch(ids));
    const std::vector<butil::EndPoint> before = SelectAll(lb.get(), NKEY);
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(ids[3].id, &ptr));
    const butil::EndPoint changed = ptr->remote_side();

    // Keys moved between servers that are not changed.
    auto count_unnecessary = [&](const std::vector<butil::EndPoint>& after) {
        size_t n = 0;
        for (size_t i = 0; i < NKEY; ++i) {
            n += (before[i] != after[i] && before[i] != changed);
        }
        return n;
    };
    ASSERT_TRUE(lb->RemoveServer(ids[3]));
    const std::vector<butil::EndPoint> removed = SelectAll(lb.get(), NKEY);
    ASSERT_EQ(0, std::count(removed.begin(), removed.end(), changed));
    const size_t moved_by_removal = count_unnecessary(removed);

    ASSERT_TRUE(lb->AddServer(CreateServer(3, "32")));
    const std::vector<butil::EndPoint> halved = SelectAll(lb.get(), NKEY);
    const double ratio =
        (double)std::count(halved.begin(), halved.end(), changed)
        / std::count(before.begin(), before.end(), changed);
    EXPECT_NEAR(0.5, ratio, 0.15);
    const size_t moved_by_weight = count_unnecessary(halved);

    LOG(INFO) << GetParam() << " unnecessarily moved "
              << 100.0 * moved_by_removal / NKEY << "% by removal, "
              << 100.0 * moved_by_weight / NKEY << "% by weight change";
    if (minimal) {
        EXPECT_EQ(0u, moved_by_removal);
        EXPECT_EQ(0u, moved_by_weight);
    } else {
        EXPECT_LT(moved_by_removal, NKEY / 50);
        EXPECT_LT(moved_by_weight, NKEY / 50);
    }

    // Get back to the original state.
    ASSERT_TRUE(lb->RemoveServer(brpc::ServerId(_sockets.back())));
    ASSERT_TRUE(lb->AddServer(ids[3]));
    ASSERT_EQ(before, SelectAll(lb.get(), NKEY));
}

TEST_P(WeightedHashingTest, excluded_and_unavailable_servers) {
    LBPtr lb = NewLB(GetParam());
    const std::vector<brpc::ServerId> ids = CreateServers(4, "64");
    ASSERT_EQ(4u, lb->AddServersInBatch(ids));

    std::unique_ptr<brpc::ExcludedServers, void(*)(brpc::ExcludedServers*)>
        excluded(brpc::ExcludedServers::Create(4),
                 brpc::ExcludedServers::Destroy);
    excluded->Add(ids[0].id);
    ASSERT_EQ(0, brpc::Socket::SetFailed(ids[1].id));
    std::map<brpc::SocketId, int> counts;
    for (int i = 0; i < 1000; ++i) {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, Select(lb.get(), i, &ptr, excluded.get()));
        ++counts[ptr->id()];
    }
    // Keys of the two servers spread to both of the others.
    ASSERT_EQ(2u, counts.size());
    ASSERT_GT(counts[ids[2].id], 300);
    ASSERT_GT(counts[ids[3].id], 300);

    // Excluded servers are used when there's no other choice.
    ASSERT_EQ(0, brpc::Socket::SetFailed(ids[2].id));
    ASSERT_EQ(0, brpc::Socket::SetFailed(ids[3].id));
    for (int i = 0; i < 100; ++i) {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, Select(lb.get(), i, &ptr, excluded.get()));
        ASSERT_EQ(ids[0].id, ptr->id());
    }

    ASSERT_EQ(0, brpc::Socket::SetFailed(ids[0].id));
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(EHOSTDOWN, Select(lb.get(), 1, &ptr));
}

TEST_P(WeightedHashingTest, single_server) {
    LBPtr lb = NewLB(GetParam());
    const brpc::ServerId id = CreateServer(0, "64");
    ASSERT_TRUE(lb->AddServer(id));
    for (int i = 0; i < 100; ++i) {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, Select(lb.get(), i, &ptr));
        ASSERT_EQ(id.id, ptr->id());
    }
}

TEST_P(WeightedHashingTest, logoff_server_is_not_selected) {
    LBPtr lb = NewLB(GetParam());
    const std::vector<brpc::ServerId> ids = CreateServers(3, "64");
    ASSERT_EQ(3u, lb->AddServersInBatch(ids));
    brpc::SocketUniquePtr logoff;
    ASSERT_EQ(0, brpc::Socket::Address(ids[0].id, &logoff));
    logoff->SetLogOff();
    for (int i = 0; i < 1000; ++i) {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, Select(lb.get(), i, &ptr));
        ASSERT_NE(ids[0].id, ptr->id());
    }
}

TEST_P(WeightedHashingTest, retry_goes_to_same_server) {
    // A retried request excludes the server tried before. It should go to the
    // same server each time so that affinity is kept.
    LBPtr lb = NewLB(GetParam());
    ASSERT_EQ(50u, lb->AddServersInBatch(CreateServers(50, "64")));
    std::map<brpc::SocketId, int> alternatives;
    for (int i = 0; i < 1000; ++i) {
        brpc::SocketUniquePtr first;
        ASSERT_EQ(0, Select(lb.get(), i, &first));
        std::unique_ptr<brpc::ExcludedServers, void(*)(brpc::ExcludedServers*)>
            excluded(brpc::ExcludedServers::Create(1),
                     brpc::ExcludedServers::Destroy);
        excluded->Add(first->id());
        brpc::SocketUniquePtr second;
        ASSERT_EQ(0, Select(lb.get(), i, &second, excluded.get()));
        ASSERT_NE(first->id(), second->id());
        ++alternatives[second->id()];
        brpc::SocketUniquePtr again;
        ASSERT_EQ(0, Select(lb.get(), i, &again, excluded.get()));
        ASSERT_EQ(second->id(), again->id());
    }
    // Retries are not concentrated on a few servers.
    ASSERT_EQ(50u, alternatives.size());
}

TEST_P(WeightedHashingTest, all_kinds_of_addresses) {
    LBPtr lb = NewLB(GetParam());
    const char* const addrs[] = {
        "10.92.115.19:8833",
        "[2408:871a:2100:3:0:ff:b025:348d]:8833",
        "unix:test.sock",
    };
    for (const char* addr : addrs) {
        ASSERT_TRUE(lb->AddServer(CreateServer(addr, "64"))) << addr;
    }
    std::map<brpc::SocketId, int> counts;
    for (int i = 0; i < 9000; ++i) {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, Select(lb.get(), i, &ptr));
        ++counts[ptr->id()];
    }
    ASSERT_EQ(3u, counts.size());
    for (const auto& item : counts) {
        EXPECT_NEAR(3000, item.second, 300);
    }
}

TEST_P(WeightedHashingTest, mapping_is_same_in_all_processes) {
    // IPv6 and unix socket addresses are represented by ids allocated in the
    // process, which must not affect the mapping. Since a test can't observe
    // other processes, compare with a constant mapping instead.
    const char* const addrs[] = {
        "unix:mapping_b.sock", "[2001:db8::3]:8000", "10.1.0.2:8000",
        "[2001:db8::1]:8000", "unix:mapping_a.sock", "10.1.0.1:8000",
        "[2001:db8::2]:8000",
    };
    LBPtr lb = NewLB(GetParam());
    std::map<brpc::SocketId, int> indexes;
    for (size_t i = 0; i < ARRAY_SIZE(addrs); ++i) {
        const brpc::ServerId id = CreateServer(addrs[i], "64");
        indexes[id.id] = i;
        ASSERT_TRUE(lb->AddServer(id));
    }
    std::string mapping;
    for (int i = 0; i < 64; ++i) {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, Select(lb.get(), i, &ptr));
        mapping += std::to_string(indexes[ptr->id()]);
    }
    ASSERT_EQ(std::string(GetParam()) == "c_maglev"
              ? "20330006413452633125003520553630"
                "62605242026134223624212466115513"
              : "35141132201102650433341326153221"
                "41564304055064321562614313126125", mapping);
}

TEST_P(WeightedHashingTest, regular_request_codes_are_spread) {
    // Users may set ids as request_code directly without hashing them.
    LBPtr lb = NewLB(GetParam());
    ASSERT_EQ(10u, lb->AddServersInBatch(CreateServers(10, "64")));
    for (const uint64_t step : { (uint64_t)1, (uint64_t)65537,
                                 (uint64_t)1 << 32 }) {
        SCOPED_TRACE(step);
        std::map<brpc::SocketId, int> counts;
        for (uint64_t i = 0; i < 10000; ++i) {
            brpc::SocketUniquePtr ptr;
            ASSERT_EQ(0, Select(lb.get(), i * step, &ptr));
            ++counts[ptr->id()];
        }
        ASSERT_EQ(10u, counts.size());
        for (const auto& item : counts) {
            EXPECT_NEAR(1000, item.second, 200);
        }
    }
}

TEST_P(WeightedHashingTest, select_while_servers_change) {
    LBPtr lb = NewLB(GetParam());
    const std::vector<brpc::ServerId> ids = CreateServers(20, "64");
    // ids[0] always exists so that selections never fail.
    ASSERT_TRUE(lb->AddServer(ids[0]));
    const std::vector<brpc::ServerId> others(ids.begin() + 1, ids.end());

    butil::atomic<bool> stop(false);
    butil::atomic<size_t> nfail(0);
    butil::atomic<size_t> nselect(0);
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&, i] {
            for (uint64_t code = i; !stop.load(); ++code) {
                brpc::SocketUniquePtr ptr;
                nfail.fetch_add(Select(lb.get(), code, &ptr) != 0);
                nselect.fetch_add(1);
            }
        });
    }
    // Keep changing servers until enough selections ran concurrently.
    for (int i = 0; i < 50 || nselect.load() < 100000; ++i) {
        EXPECT_EQ(others.size(), lb->AddServersInBatch(others));
        EXPECT_EQ(others.size(), lb->RemoveServersInBatch(others));
    }
    stop.store(true);
    for (std::thread& t : threads) {
        t.join();
    }
    ASSERT_EQ(0u, nfail.load());
}

TEST_P(WeightedHashingTest, registered) {
    brpc::GlobalInitializeOrDie();
    brpc::SharedLoadBalancer lb;
    ASSERT_EQ(0, lb.Init(GetParam()));
    brpc::SharedLoadBalancer bad;
    ASSERT_NE(0, bad.Init((std::string(GetParam()) + ":foo=1").c_str()));
}

TEST_P(WeightedHashingTest, performance) {
    LBPtr lb = NewLB(GetParam());
    const std::vector<brpc::ServerId> ids = CreateServers(600, "64");
    butil::Timer tm;
    tm.start();
    ASSERT_EQ(600u, lb->AddServersInBatch(ids));
    tm.stop();
    const int64_t add_us = tm.u_elapsed();
    const int N = 200000;
    tm.start();
    for (int i = 0; i < N; ++i) {
        brpc::SocketUniquePtr ptr;
        Select(lb.get(), i, &ptr);
    }
    tm.stop();
    LOG(INFO) << GetParam() << " with 600 servers: add=" << add_us
              << "us select=" << tm.n_elapsed() / N << "ns";
}

class EchoServiceImpl : public test::EchoService {
public:
    EchoServiceImpl() : ncall(0) {}
    void Echo(google::protobuf::RpcController*, const test::EchoRequest* req,
              test::EchoResponse* res,
              google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        ncall.fetch_add(1, butil::memory_order_relaxed);
        res->set_message(req->message());
    }
    butil::atomic<int> ncall;
};

TEST_P(WeightedHashingTest, access_servers_by_channel) {
    const int NSERVER = 3;
    const int weights[NSERVER] = { 1, 2, 1 };
    EchoServiceImpl services[NSERVER];
    brpc::Server servers[NSERVER];
    std::string url = "list://";
    for (int i = 0; i < NSERVER; ++i) {
        ASSERT_EQ(0, servers[i].AddService(
            &services[i], brpc::SERVER_DOESNT_OWN_SERVICE));
        ASSERT_EQ(0, servers[i].Start("127.0.0.1:0", nullptr));
        butil::string_appendf(&url, "%s127.0.0.1:%d %d", (i == 0 ? "" : ","),
                              servers[i].listen_address().port, weights[i]);
    }
    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.timeout_ms = 5000;
    ASSERT_EQ(0, channel.Init(url.c_str(), GetParam(), &options));
    test::EchoService_Stub stub(&channel);
    test::EchoRequest req;
    req.set_message("hello");

    {
        brpc::Controller cntl;
        test::EchoResponse res;
        stub.Echo(&cntl, &req, &res, nullptr);
        ASSERT_EQ(EINVAL, cntl.ErrorCode()) << "request_code is not set";
    }

    const int NKEY = 1000;
    std::vector<butil::EndPoint> selected(NKEY);
    for (int round = 0; round < 2; ++round) {
        for (int i = 0; i < NKEY; ++i) {
            brpc::Controller cntl;
            cntl.set_request_code(i);
            test::EchoResponse res;
            stub.Echo(&cntl, &req, &res, nullptr);
            ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
            if (round == 0) {
                selected[i] = cntl.remote_side();
            } else {
                ASSERT_EQ(selected[i], cntl.remote_side()) << "key=" << i;
            }
        }
    }
    // Ports are random so is the distribution. The tolerance is more than 6
    // times of the standard deviation.
    for (int i = 0; i < NSERVER; ++i) {
        EXPECT_NEAR(NKEY * weights[i] / 4, services[i].ncall.load() / 2, 100);
    }

    // Requests to the stopped server are retried on others, the rest are not
    // affected.
    const butil::EndPoint stopped = servers[0].listen_address();
    servers[0].Stop(0);
    servers[0].Join();
    for (int i = 0; i < NKEY; ++i) {
        brpc::Controller cntl;
        cntl.set_request_code(i);
        test::EchoResponse res;
        stub.Echo(&cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        if (selected[i] != stopped) {
            ASSERT_EQ(selected[i], cntl.remote_side()) << "key=" << i;
        } else {
            ASSERT_NE(stopped, cntl.remote_side()) << "key=" << i;
        }
    }
}

TEST_P(WeightedHashingTest, servers_without_address_need_names) {
    // What sub channels of SelectiveChannel look like.
    LBPtr lb = NewLB(GetParam());
    for (const char* tag : { "", "1", "1@" }) {
        ASSERT_FALSE(lb->AddServer(CreateServer("0.0.0.0:0", tag))) << tag;
    }
    ASSERT_FALSE(lb->AddServer(CreateServer("0.0.0.0:0", "x@a")));
    const brpc::ServerId a = CreateServer("0.0.0.0:0", "1@a");
    ASSERT_TRUE(lb->AddServer(a));
    ASSERT_FALSE(lb->AddServer(CreateServer("0.0.0.0:0", "2@a")))
        << "duplicated name";
    ASSERT_TRUE(lb->AddServer(CreateServer("0.0.0.0:0", "@b")));
    // A name can be reused after being removed, e.g. to change the weight.
    ASSERT_TRUE(lb->RemoveServer(a));
    ASSERT_TRUE(lb->AddServer(CreateServer("0.0.0.0:0", "2@a")));
    // Servers with address are not affected.
    ASSERT_TRUE(lb->AddServer(CreateServer("0.0.0.0:8000", "1")));
}

TEST_P(WeightedHashingTest, servers_without_address_are_identified_by_names) {
    const size_t NKEY = 20000;
    // Names of the selected servers.
    auto select = [&](const std::vector<std::string>& tags) {
        LBPtr lb = NewLB(GetParam());
        std::map<brpc::SocketId, std::string> names;
        for (const std::string& tag : tags) {
            const brpc::ServerId id = CreateServer("0.0.0.0:0", tag);
            names[id.id] = tag.substr(tag.find('@') + 1);
            EXPECT_TRUE(lb->AddServer(id));
        }
        std::vector<std::string> result;
        for (size_t i = 0; i < NKEY; ++i) {
            brpc::SocketUniquePtr ptr;
            const int rc = Select(lb.get(), i, &ptr);
            EXPECT_EQ(0, rc);
            if (rc != 0) {
                break;
            }
            result.push_back(names[ptr->id()]);
        }
        return result;
    };
    const std::vector<std::string> equal = select({ "1@a", "1@b" });
    EXPECT_NEAR(NKEY / 2, std::count(equal.begin(), equal.end(), "a"), 600);
    const std::vector<std::string> weighted = select({ "1@a", "3@b" });
    EXPECT_NEAR(NKEY / 4, std::count(weighted.begin(), weighted.end(), "a"),
                600);
    // Independent of the order of adding.
    EXPECT_EQ(weighted, select({ "3@b", "1@a" }));
}

TEST_P(WeightedHashingTest, weights_are_kept_without_the_heaviest_server) {
    const int N = 100000;
    for (const bool failed : { false, true }) {
        SCOPED_TRACE(failed);
        LBPtr lb = NewLB(GetParam());
        const std::vector<brpc::ServerId> ids = {
            CreateServer(0, "1000"), CreateServer(1, "10"),
            CreateServer(2, "1") };
        ASSERT_EQ(3u, lb->AddServersInBatch(ids));
        std::unique_ptr<brpc::ExcludedServers, void(*)(brpc::ExcludedServers*)>
            excluded(brpc::ExcludedServers::Create(1),
                     brpc::ExcludedServers::Destroy);
        if (failed) {
            ASSERT_EQ(0, brpc::Socket::SetFailed(ids[0].id));
        } else {
            excluded->Add(ids[0].id);
        }
        int count = 0;
        for (int i = 0; i < N; ++i) {
            brpc::SocketUniquePtr ptr;
            ASSERT_EQ(0, Select(lb.get(), i, &ptr, excluded.get()));
            ASSERT_NE(ids[0].id, ptr->id());
            count += (ptr->id() == ids[2].id);
        }
        EXPECT_NEAR(N / 11, count, N / 100);
    }
}

TEST_P(WeightedHashingTest, batch_changes_with_many_weights) {
    LBPtr lb = NewLB(GetParam());
    LBPtr expected_lb = NewLB(GetParam());
    std::vector<brpc::ServerId> ids;
    std::vector<brpc::ServerId> removed;
    std::vector<brpc::ServerId> kept;
    for (int i = 0; i < 200; ++i) {
        // Some weights are shared, some are not.
        const int weight = (i % 2 ? i + 1 : i % 5 + 1);
        ids.push_back(CreateServer(i, std::to_string(weight)));
        (i % 3 ? kept : removed).push_back(ids.back());
    }
    ASSERT_EQ(ids.size(), lb->AddServersInBatch(ids));
    ASSERT_EQ(removed.size(), lb->RemoveServersInBatch(removed));
    ASSERT_EQ(0u, lb->RemoveServersInBatch(removed));
    ASSERT_EQ(kept.size(), expected_lb->AddServersInBatch(kept));
    ASSERT_EQ(SelectAll(expected_lb.get(), 10000), SelectAll(lb.get(), 10000));
}

TEST_P(WeightedHashingTest, access_sub_channels_of_selective_channel) {
    EchoServiceImpl services[2];
    brpc::Server servers[2];
    brpc::SelectiveChannel schan;
    brpc::ChannelOptions options;
    options.timeout_ms = 5000;
    ASSERT_EQ(0, schan.Init(GetParam(), &options));
    for (int i = 0; i < 2; ++i) {
        ASSERT_EQ(0, servers[i].AddService(
            &services[i], brpc::SERVER_DOESNT_OWN_SERVICE));
        ASSERT_EQ(0, servers[i].Start("127.0.0.1:0", nullptr));
        std::unique_ptr<brpc::Channel> channel(new brpc::Channel);
        ASSERT_EQ(0, channel->Init(servers[i].listen_address(), nullptr));
        if (i == 0) {
            std::unique_ptr<brpc::Channel> unnamed(new brpc::Channel);
            ASSERT_EQ(0, unnamed->Init(servers[i].listen_address(), nullptr));
            // The channel is deleted by schan even if adding fails.
            ASSERT_NE(0, schan.AddChannel(unnamed.release(), "1", nullptr));
        }
        ASSERT_EQ(0, schan.AddChannel(channel.release(),
                                      i == 0 ? "1@a" : "2@b", nullptr));
    }
    test::EchoService_Stub stub(&schan);
    test::EchoRequest req;
    req.set_message("hello");
    const int NKEY = 2000;
    for (int i = 0; i < NKEY; ++i) {
        brpc::Controller cntl;
        cntl.set_request_code(i);
        test::EchoResponse res;
        stub.Echo(&cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    }
    EXPECT_NEAR(NKEY / 3, services[0].ncall.load(), NKEY / 10);
    EXPECT_EQ(NKEY, services[0].ncall.load() + services[1].ncall.load());
}

TEST_P(WeightedHashingTest, merge_many_weights_into_existing_ones) {
    LBPtr lb = NewLB(GetParam());
    LBPtr expected_lb = NewLB(GetParam());
    std::vector<brpc::ServerId> all;
    std::vector<brpc::ServerId> batches[2];
    for (int i = 0; i < 200; ++i) {
        // Descending weights, and weights of the batches are interleaved.
        all.push_back(CreateServer(i, std::to_string(200 - i + i % 3)));
        batches[i % 2].push_back(all.back());
    }
    ASSERT_EQ(100u, lb->AddServersInBatch(batches[0]));
    ASSERT_EQ(100u, lb->AddServersInBatch(batches[1]));
    ASSERT_EQ(200u, expected_lb->AddServersInBatch(all));
    ASSERT_EQ(SelectAll(expected_lb.get(), 10000), SelectAll(lb.get(), 10000));
}

class MaglevTest : public WeightedHashingTest {};
class HRWTest : public WeightedHashingTest {};

TEST_F(MaglevTest, table_size) {
    // Neither too small, not prime, too large nor malformed.
    for (const char* params : { "table_size=1", "table_size=65536",
                                "table_size=5000077", "table_size=abc",
                                "table_size=", "size=65537" }) {
        SCOPED_TRACE(params);
        ASSERT_FALSE(NewLB("c_maglev", params));
    }
    ASSERT_NE(std::string::npos,
              DescribeLB(NewLB("c_maglev").get()).find("table_size=65537 "));
    ASSERT_NE(std::string::npos,
              DescribeLB(NewLB("c_maglev", "table_size=251").get())
              .find("table_size=251 "));

    ASSERT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "maglev_table_size", "65536").empty());
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "maglev_table_size", "655373").empty());
    ASSERT_NE(std::string::npos,
              DescribeLB(NewLB("c_maglev").get()).find("table_size=655373 "));
}

TEST_F(MaglevTest, slots_are_balanced) {
    LBPtr lb = NewLB("c_maglev");
    ASSERT_EQ(600u, lb->AddServersInBatch(CreateServers(600, "64")));
    // 65537 / 600 = 109.2
    ASSERT_EQ("Maglev{table_size=65537 n=600 min_slots_per_server=109"
              " max_slots_per_server=110}", DescribeLB(lb.get()));
}

TEST_F(MaglevTest, tiny_weight_still_has_slots) {
    LBPtr lb = NewLB("c_maglev", "table_size=251");
    ASSERT_TRUE(lb->AddServer(CreateServer(0, "1")));
    ASSERT_TRUE(lb->AddServer(CreateServer(1, "4294967295")));
    ASSERT_EQ("Maglev{table_size=251 n=2 min_slots_per_server=1"
              " max_slots_per_server=250}", DescribeLB(lb.get()));
}

TEST_F(MaglevTest, same_address_with_different_tags) {
    // They are different servers with separate connections.
    LBPtr lb = NewLB("c_maglev");
    const brpc::ServerId id1 = CreateServer(0, "1");
    const brpc::ServerId id3 = CreateServer(0, "3");
    ASSERT_TRUE(lb->AddServer(id1));
    ASSERT_TRUE(lb->AddServer(id3));
    std::map<brpc::SocketId, int> counts;
    for (int i = 0; i < 10000; ++i) {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, Select(lb.get(), i, &ptr));
        ++counts[ptr->id()];
    }
    EXPECT_NEAR(2500, counts[id1.id], 300);
    EXPECT_NEAR(7500, counts[id3.id], 300);
}

TEST_F(MaglevTest, same_address_with_different_tags_in_fallback) {
    LBPtr lb = NewLB("c_maglev");
    const brpc::ServerId light = CreateServer(0, "10");
    const brpc::ServerId heavy = CreateServer(0, "30");
    const brpc::ServerId down = CreateServer(1, "1000");
    ASSERT_EQ(3u, lb->AddServersInBatch({ light, heavy, down }));
    ASSERT_EQ(0, brpc::Socket::SetFailed(down.id));
    std::map<brpc::SocketId, int> counts;
    for (int i = 0; i < 40000; ++i) {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, Select(lb.get(), i, &ptr));
        ++counts[ptr->id()];
    }
    EXPECT_NEAR(10000, counts[light.id], 1000);
    EXPECT_NEAR(30000, counts[heavy.id], 1000);
}

TEST_F(MaglevTest, more_servers_than_slots) {
    LBPtr lb = NewLB("c_maglev", "table_size=7");
    const std::vector<brpc::ServerId> ids = CreateServers(20, "64");
    ASSERT_EQ(20u, lb->AddServersInBatch(ids));
    // Servers without slots are still used when others are unavailable.
    for (int i = 0; i < 20; ++i) {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, Select(lb.get(), 1, &ptr));
        ASSERT_EQ(0, brpc::Socket::SetFailed(ptr->id()));
    }
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(EHOSTDOWN, Select(lb.get(), 1, &ptr));
}

TEST_F(HRWTest, grouping_does_not_change_result) {
    LBPtr lb = NewLB("c_hrw");
    const int N = 100;
    std::vector<brpc::ServerId> ids;
    std::vector<uint64_t> hashes;
    std::vector<int> weights;
    for (int i = 0; i < N; ++i) {
        weights.push_back(i % 7 + 1);
        ids.push_back(CreateServer(i, std::to_string(weights.back())));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(ids.back().id, &ptr));
        hashes.push_back(
            brpc::policy::HashServerAddress(ptr->remote_side()).h1);
    }
    ASSERT_EQ((size_t)N, lb->AddServersInBatch(ids));
    for (uint64_t code = 0; code < 20000; ++code) {
        // Compute the draw of each server without grouping.
        double best_draw = -std::numeric_limits<double>::infinity();
        brpc::SocketId best_id = brpc::INVALID_SOCKET_ID;
        for (int i = 0; i < N; ++i) {
            const uint64_t hash =
                butil::fmix64(hashes[i] ^ butil::fmix64(code));
            const double draw =
                std::log(((hash >> 12) + 0.5) / 4503599627370496.0)
                / weights[i];
            if (draw > best_draw) {
                best_draw = draw;
                best_id = ids[i].id;
            }
        }
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, Select(lb.get(), code, &ptr));
        ASSERT_EQ(best_id, ptr->id()) << "code=" << code;
    }
}

TEST_F(HRWTest, describe) {
    LBPtr lb = NewLB("c_hrw");
    ASSERT_EQ("HRW{n=0 groups=[]}", DescribeLB(lb.get()));
    const brpc::ServerId light = CreateServer(0, "8");
    ASSERT_TRUE(lb->AddServer(light));
    ASSERT_TRUE(lb->AddServer(CreateServer(1, "64")));
    ASSERT_TRUE(lb->AddServer(CreateServer(2, "64")));
    ASSERT_EQ("HRW{n=3 groups=[{weight=8 n=1}{weight=64 n=2}]}",
              DescribeLB(lb.get()));
    // Groups without servers are removed.
    ASSERT_TRUE(lb->RemoveServer(light));
    ASSERT_EQ("HRW{n=2 groups=[{weight=64 n=2}]}", DescribeLB(lb.get()));
}

TEST_F(HRWTest, unavailable_server_is_same_as_removed) {
    LBPtr lb1 = NewLB("c_hrw");
    LBPtr lb2 = NewLB("c_hrw");
    std::vector<brpc::ServerId> ids;
    for (int i = 0; i < 20; ++i) {
        ids.push_back(CreateServer(i, std::to_string(i % 3 + 1)));
    }
    ASSERT_EQ(20u, lb1->AddServersInBatch(ids));
    ASSERT_EQ(20u, lb2->AddServersInBatch(ids));
    ASSERT_EQ(0, brpc::Socket::SetFailed(ids[5].id));
    ASSERT_TRUE(lb2->RemoveServer(ids[5]));
    ASSERT_EQ(SelectAll(lb2.get(), 10000), SelectAll(lb1.get(), 10000));
}

}  // namespace
