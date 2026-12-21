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
#include <memory>
#include <atomic>
#include <thread>
#include <gtest/gtest.h>
#include "butil/time.h"
#include "butil/macros.h"

#define BAIDU_CLEAR_OBJECT_POOL_AFTER_ALL_THREADS_QUIT
#include "butil/object_pool.h"

namespace {
struct MyObject {};
struct FreeChunkCountObject {};
struct DescribeRaceObject {};

template <size_t Size, size_t MaxSize, size_t MaxItem = 1024>
struct BlockSizeLimitedObject {
    char data[Size];
};

int nfoo_dtor = 0;
struct Foo {
    Foo() {
        x = rand() % 2;
    }
    ~Foo() {
        ++nfoo_dtor;
    }
    int x;
};
}

namespace butil {
template <size_t Size, size_t MaxSize, size_t MaxItem>
struct ObjectPoolBlockMaxSize<BlockSizeLimitedObject<Size, MaxSize, MaxItem> > {
    static const size_t value = MaxSize;
};

template <size_t Size, size_t MaxSize, size_t MaxItem>
struct ObjectPoolBlockMaxItem<BlockSizeLimitedObject<Size, MaxSize, MaxItem> > {
    static const size_t value = MaxItem;
};

template <> struct ObjectPoolBlockMaxSize<MyObject> {
    static const size_t value = 128;
};

template <> struct ObjectPoolBlockMaxItem<MyObject> {
    static const size_t value = 3;
};

template <> struct ObjectPoolFreeChunkMaxItem<MyObject> {
    static size_t value() { return 5; }
};

template <> struct ObjectPoolFreeChunkMaxItem<FreeChunkCountObject> {
    static size_t value() { return 1; }
};

template <> struct ObjectPoolValidator<Foo> {
    static bool validate(const Foo* foo) {
        return foo->x != 0;
    }
};
}

namespace {
using namespace butil;

class ObjectPoolTest : public ::testing::Test{
protected:
    ObjectPoolTest(){
    };
    virtual ~ObjectPoolTest(){};
    virtual void SetUp() {
        srand(time(0));
    };
    virtual void TearDown() {
    };
};

int nc = 0;
int nd = 0;
std::set<void*> ptr_set;
struct YellObj {
    YellObj() {
        ++nc;
        ptr_set.insert(this);
        printf("Created %p\n", this);
    }
    ~YellObj() {
        ++nd;
        ptr_set.erase(this);
        printf("Destroyed %p\n", this);
    }
    char _dummy[96];
};

TEST_F(ObjectPoolTest, change_config) {
    int a[2];
    printf("%lu\n", ARRAY_SIZE(a));
    
    ObjectPoolInfo info = describe_objects<MyObject>();
    ObjectPoolInfo zero_info = { 0, 0, 0, 0, 3, 3, 0 };
    ASSERT_EQ(0, memcmp(&info, &zero_info, sizeof(info)));

    MyObject* p = get_object<MyObject>();
    std::cout << describe_objects<MyObject>() << std::endl;
    return_object(p);
    std::cout << describe_objects<MyObject>() << std::endl;
}

struct DescribeObjectsArgs {
    std::atomic<bool>* started;
    std::atomic<bool>* done;
};

const size_t kDescribeRaceObjectCount = 100000;

void* create_objects_while_describing(void* arg) {
    DescribeObjectsArgs* args = static_cast<DescribeObjectsArgs*>(arg);
    args->started->store(true, std::memory_order_release);
    for (size_t i = 0; i < kDescribeRaceObjectCount; ++i) {
        (void)get_object<DescribeRaceObject>();
    }
    args->done->store(true, std::memory_order_release);
    return nullptr;
}

TEST_F(ObjectPoolTest, describe_while_creating_objects) {
    // Keep the pool alive while the worker's LocalPool is being destroyed.
    DescribeRaceObject* guard = get_object<DescribeRaceObject>();
    ASSERT_NE(nullptr, guard);
    std::atomic<bool> started(false);
    std::atomic<bool> done(false);
    DescribeObjectsArgs args = { &started, &done };
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, nullptr,
                                create_objects_while_describing, &args));
    while (!started.load(std::memory_order_acquire)) {
    }
    while (!done.load(std::memory_order_acquire)) {
        describe_objects<DescribeRaceObject>();
    }
    ASSERT_EQ(0, pthread_join(tid, nullptr));
    // The count assertion catches non-atomic or incomplete publication on
    // regular builds; TSan additionally detects the concurrent access race.
    ASSERT_EQ(kDescribeRaceObjectCount + 1,
              describe_objects<DescribeRaceObject>().item_num);
    return_object(guard);
    clear_objects<DescribeRaceObject>();
}

template <typename T>
void check_block_capacity(size_t expected_capacity) {
    typedef typename ObjectPool<T>::Block Block;
    typedef typename ObjectPool<T>::BlockItem BlockItem;
    const size_t max_size = ObjectPoolBlockMaxSize<T>::value;
    if (max_size >= sizeof(BlockItem)) {
        EXPECT_LE(sizeof(Block::items), max_size);
    } else {
        EXPECT_EQ(sizeof(BlockItem), sizeof(Block::items));
    }

    clear_objects<T>();
    EXPECT_EQ(0u, describe_objects<T>().total_size);
    EXPECT_EQ(expected_capacity, describe_objects<T>().block_item_num);
    std::vector<T*> objects;
    for (size_t i = 0; i < expected_capacity; ++i) {
        T* obj = get_object<T>();
        ASSERT_TRUE(obj);
        obj->data[0] = 'x';
        objects.push_back(obj);
    }
    EXPECT_EQ(1u, describe_objects<T>().block_num);
    EXPECT_EQ(sizeof(Block::items), describe_objects<T>().total_size);
    T* next = get_object<T>();
    ASSERT_TRUE(next);
    EXPECT_EQ(2u, describe_objects<T>().block_num);
    EXPECT_EQ(2 * sizeof(Block::items), describe_objects<T>().total_size);
    EXPECT_EQ(0, return_object(next));
    EXPECT_EQ(next, get_object<T>());
    EXPECT_EQ(0, return_object(next));
    for (T* obj : objects) {
        EXPECT_EQ('x', obj->data[0]);
        EXPECT_EQ(0, return_object(obj));
    }
    EXPECT_EQ(2 * sizeof(Block::items), describe_objects<T>().total_size);
    clear_objects<T>();
    EXPECT_EQ(0u, describe_objects<T>().total_size);
}

TEST_F(ObjectPoolTest, total_size_counts_slot_storage) {
    clear_objects<char>();
    EXPECT_EQ(0u, describe_objects<char>().total_size);
    char* obj = get_object<char>();
    ASSERT_TRUE(obj);
    const ObjectPoolInfo info = describe_objects<char>();
    EXPECT_EQ(1u, info.item_num);
#ifdef BUTIL_USE_ASAN
    EXPECT_EQ(2048u, info.total_size);
#else
    EXPECT_EQ(256u, info.total_size);
#endif
    EXPECT_EQ(0, return_object(obj));
    EXPECT_EQ(info.total_size, describe_objects<char>().total_size);
    clear_objects<char>();
    EXPECT_EQ(0u, describe_objects<char>().total_size);
}

TEST_F(ObjectPoolTest, block_size_limit_includes_slot_padding) {
#ifdef BUTIL_USE_ASAN
    check_block_capacity<BlockSizeLimitedObject<1, 1024> >(128);
    check_block_capacity<BlockSizeLimitedObject<9, 1024> >(64);
#else
    check_block_capacity<BlockSizeLimitedObject<1, 1024> >(1024);
    check_block_capacity<BlockSizeLimitedObject<9, 1024> >(113);
#endif
}

TEST_F(ObjectPoolTest, block_size_limit_keeps_at_least_one_object) {
    check_block_capacity<BlockSizeLimitedObject<1, 1> >(1);
    check_block_capacity<BlockSizeLimitedObject<9, 8> >(1);
    check_block_capacity<BlockSizeLimitedObject<1, 0> >(1);
}

TEST_F(ObjectPoolTest, block_size_limit_preserves_item_limit) {
    check_block_capacity<BlockSizeLimitedObject<1, 1024, 3> >(3);
}

struct NonDefaultCtorObject {
    explicit NonDefaultCtorObject(int value) : _value(value) {}
    NonDefaultCtorObject(int value, int dummy) : _value(value + dummy) {}

    int _value;
};

TEST_F(ObjectPoolTest, sanity) {
    ptr_set.clear();
    NonDefaultCtorObject* p1 = get_object<NonDefaultCtorObject>(10);
    ASSERT_EQ(10, p1->_value);
    NonDefaultCtorObject* p2 = get_object<NonDefaultCtorObject>(100, 30);
    ASSERT_EQ(130, p2->_value);
    
    printf("BLOCK_NITEM=%lu\n", ObjectPool<YellObj>::BLOCK_NITEM);
    
    nc = 0;
    nd = 0;
     {
        YellObj* o1 = get_object<YellObj>();
        ASSERT_TRUE(o1);
        
        ASSERT_EQ(1, nc);
        ASSERT_EQ(0, nd);

        YellObj* o2 = get_object<YellObj>();
        ASSERT_TRUE(o2);

        ASSERT_EQ(2, nc);
        ASSERT_EQ(0, nd);
        
        return_object(o1);
        ASSERT_EQ(2, nc);
        ASSERT_EQ(0, nd);

        return_object(o2);
        ASSERT_EQ(2, nc);
        ASSERT_EQ(0, nd);
    }
    ASSERT_EQ(0, nd);

    clear_objects<YellObj>();
    ASSERT_EQ(2, nd);
    ASSERT_TRUE(ptr_set.empty()) << ptr_set.size();
}

TEST_F(ObjectPoolTest, validator) {
    nfoo_dtor = 0;
    int nfoo = 0;
    for (int i = 0; i < 100; ++i) {
        Foo* foo = get_object<Foo>();
        if (foo) {
            ASSERT_EQ(1, foo->x);
            ++nfoo;
        }
    }
    ASSERT_EQ(nfoo + nfoo_dtor, 100);
    ASSERT_EQ((size_t)nfoo, describe_objects<Foo>().item_num);
}

TEST_F(ObjectPoolTest, get_int) {
    clear_objects<int>();
    
    // Perf of this test is affected by previous case.
    const size_t N = 100000;
    
    butil::Timer tm;

    // warm up
    int* p = get_object<int>();
    *p = 0;
    return_object(p);
    delete (new int);
    
    tm.start();
    for (size_t i = 0; i < N; ++i) {
        *get_object<int>() = i;
    }
    tm.stop();
    printf("get a int takes %.1fns\n", tm.n_elapsed()/(double)N);
    
    std::vector<std::unique_ptr<int>> new_ints;
    new_ints.reserve(N);
    tm.start();
    for (size_t i = 0; i < N; ++i) {
        int* pi = new int;
        *pi = i;
        new_ints.emplace_back(pi);
    }    
    tm.stop();
    printf("new a int takes %" PRId64 "ns\n", tm.n_elapsed()/N);

    std::cout << describe_objects<int>() << std::endl;
    clear_objects<int>();
    std::cout << describe_objects<int>() << std::endl;
}


struct SilentObj {
    char buf[sizeof(YellObj)];
};

TEST_F(ObjectPoolTest, get_perf) {
    const size_t N = 10000;
    std::vector<SilentObj*> new_list;
    new_list.reserve(N);
    
    butil::Timer tm1, tm2;

    // warm up
    return_object(get_object<SilentObj>());
    delete (new SilentObj);

    // Run twice, the second time will be must faster.
    for (size_t j = 0; j < 2; ++j) {

        tm1.start();
        for (size_t i = 0; i < N; ++i) {
            get_object<SilentObj>();
        }
        tm1.stop();
        printf("get a SilentObj takes %" PRId64 "ns\n", tm1.n_elapsed()/N);
        //clear_objects<SilentObj>(); // free all blocks
        
        tm2.start();
        for (size_t i = 0; i < N; ++i) {
            new_list.push_back(new SilentObj);
        }    
        tm2.stop();
        printf("new a SilentObj takes %" PRId64 "ns\n", tm2.n_elapsed()/N);
        for (size_t i = 0; i < new_list.size(); ++i) {
            delete new_list[i];
        }
        new_list.clear();
    }

    std::cout << describe_objects<SilentObj>() << std::endl;
}

struct FreeChunkCountArgs {
    FreeChunkCountObject* first;
    FreeChunkCountObject* second;
};

void* add_two_free_chunks(void* arg) {
    FreeChunkCountArgs* args = static_cast<FreeChunkCountArgs*>(arg);
    args->first = get_object<FreeChunkCountObject>();
    args->second = get_object<FreeChunkCountObject>();
    return_object(args->first);
    return_object(args->second);
    return nullptr;
}

TEST_F(ObjectPoolTest, free_chunk_count_tracks_push_and_pop) {
    // Keep the main LocalPool alive so worker teardown does not clear chunks.
    FreeChunkCountObject* guard = get_object<FreeChunkCountObject>();
    ASSERT_NE(nullptr, guard);
    FreeChunkCountArgs args = { nullptr, nullptr };
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, nullptr, add_two_free_chunks, &args));
    ASSERT_EQ(0, pthread_join(tid, nullptr));

    FreeChunkCountObject* first = get_object<FreeChunkCountObject>();
    FreeChunkCountObject* second = get_object<FreeChunkCountObject>();
    ASSERT_NE(nullptr, first);
    ASSERT_NE(nullptr, second);
    ASSERT_TRUE(first == args.first || first == args.second);
    ASSERT_TRUE(second == args.first || second == args.second);
    ASSERT_NE(first, second);

    return_object(first);
    return_object(second);
    return_object(guard);
    clear_objects<FreeChunkCountObject>();
}

struct D { int val[1]; };

void* get_and_return_int(void*) {
    // Perf of this test is affected by previous case.
    const size_t N = 100000;
    std::vector<D*> v;
    v.reserve(N);
    butil::Timer tm0, tm1, tm2;
    D tmp = D();
    int sr = 0;

    // warm up
    tm0.start();
    return_object(get_object<D>());
    tm0.stop();

    printf("[%lu] warmup=%" PRId64 "\n", (size_t)pthread_self(), tm0.n_elapsed());

    for (int j = 0; j < 5; ++j) {
        v.clear();
        sr = 0;
        
        tm1.start();
        for (size_t i = 0; i < N; ++i) {
            D* p = get_object<D>();
            *p = tmp;
            v.push_back(p);
        }
        tm1.stop();

        std::random_shuffle(v.begin(), v.end());

        tm2.start();
        for (size_t i = 0; i < v.size(); ++i) {
            sr += return_object(v[i]);
        }
        tm2.stop();

        if (0 != sr) {
            printf("%d return_object failed\n", sr);
        }
        
        printf("[%lu:%d] get<D>=%.1f return<D>=%.1f\n",
                 (size_t)pthread_self(), j, tm1.n_elapsed()/(double)N,
                 tm2.n_elapsed()/(double)N);
    }
    return nullptr;
}

void* new_and_delete_int(void*) {
    const size_t N = 100000;
    std::vector<D*> v2;
    v2.reserve(N);
    butil::Timer tm0, tm1, tm2;
    D tmp = D();

    for (int j = 0; j < 3; ++j) {
        v2.clear();
        
        // warm up
        delete (new D);

        tm1.start();
        for (size_t i = 0; i < N; ++i) {
            D *p = new D;
            *p = tmp;
            v2.push_back(p);
        }
        tm1.stop();

        std::random_shuffle(v2.begin(), v2.end());

        tm2.start();
        for (size_t i = 0; i < v2.size(); ++i) {
            delete v2[i];
        }
        tm2.stop();
        
        printf("[%lu:%d] new<D>=%.1f delete<D>=%.1f\n",
                 (size_t)pthread_self(), j, tm1.n_elapsed()/(double)N,
                 tm2.n_elapsed()/(double)N);
    }
    
    return nullptr;
}

TEST_F(ObjectPoolTest, get_and_return_int_single_thread) {
    get_and_return_int(nullptr);
    new_and_delete_int(nullptr);
}

TEST_F(ObjectPoolTest, get_and_return_int_multiple_threads) {
    pthread_t tid[16];
    for (size_t i = 0; i < ARRAY_SIZE(tid); ++i) {
        ASSERT_EQ(0, pthread_create(&tid[i], nullptr, get_and_return_int, nullptr));
    }
    for (size_t i = 0; i < ARRAY_SIZE(tid); ++i) {
        pthread_join(tid[i], nullptr);
    }

    pthread_t tid2[16];
    for (size_t i = 0; i < ARRAY_SIZE(tid2); ++i) {
        ASSERT_EQ(0, pthread_create(&tid2[i], nullptr, new_and_delete_int, nullptr));
    }
    for (size_t i = 0; i < ARRAY_SIZE(tid2); ++i) {
        pthread_join(tid2[i], nullptr);
    }

    std::cout << describe_objects<D>() << std::endl;
    clear_objects<D>();
    ObjectPoolInfo info = describe_objects<D>();
    ObjectPoolInfo zero_info = { 0, 0, 0, 0, ObjectPoolBlockMaxItem<D>::value,
                                 ObjectPoolBlockMaxItem<D>::value, 0 };
    ASSERT_EQ(0, memcmp(&info, &zero_info, sizeof(info)));
}

TEST_F(ObjectPoolTest, verify_get) {
    clear_objects<int>();
    std::cout << describe_objects<int>() << std::endl;
                              
    std::vector<int*> v;
    v.reserve(100000);
    for (int i = 0; (size_t)i < v.capacity(); ++i)  {
        int* p = get_object<int>();
        *p = i;
        v.push_back(p);
    }
    int i;
    for (i = 0; (size_t)i < v.size() && *v[i] == i; ++i);
    ASSERT_EQ(v.size(), (size_t)i) << "i=" << i << ", " << *v[i];

    clear_objects<int>();
}
} // namespace

namespace {
std::atomic<int> idle_objects_alive(0);
size_t idle_chunk_size = 4;
struct IdleObject {
    IdleObject() : in_use(false), processed(false) { ++idle_objects_alive; }
    ~IdleObject() { --idle_objects_alive; }
    std::atomic<bool> in_use;
    bool processed;
};
}

namespace butil {
template <> struct ObjectPoolBlockMaxItem<IdleObject> {
    static const size_t value = 4;
};
template <> struct ObjectPoolFreeChunkMaxItem<IdleObject> {
    static size_t value() { return idle_chunk_size; }
};
}

namespace {
typedef butil::ObjectPool<IdleObject> IdlePool;

class ObjectPoolIdleTest : public ::testing::Test {
protected:
    void TearDown() override {
        butil::clear_objects<IdleObject>();
        EXPECT_EQ(0, idle_objects_alive.load());
        idle_chunk_size = 4;
    }
    void fill(size_t n) {
        std::vector<IdleObject*> objects;
        for (size_t i = 0; i < n; ++i) {
            objects.push_back(butil::get_object<IdleObject>());
        }
        for (IdleObject* obj : objects) {
            ASSERT_EQ(0, butil::return_object(obj));
        }
    }
    void check_count() {
        IdlePool* pool = IdlePool::singleton();
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        EXPECT_EQ(pool->_free_chunks.size() + pool->_cold_chunks.size() +
                      pool->_dormant_chunks.size(),
                  pool->_nchunks.load(butil::memory_order_relaxed));
    }
};

TEST_F(ObjectPoolIdleTest, age_budget_and_tls) {
    fill(13);  // Three global chunks and one TLS object.
    IdlePool* pool = IdlePool::singleton();
    size_t calls = 0;
    auto process = [&calls](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->in_use.load());
        EXPECT_FALSE(obj->processed);
        obj->processed = true;
        ++calls;
    };
    EXPECT_EQ(0u, butil::process_idle_objects<IdleObject>(INT64_MAX, 64, process));
    EXPECT_EQ(0u, butil::process_idle_objects<IdleObject>(0, 0, process));
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        ASSERT_EQ(3u, pool->_free_chunks.size());
        EXPECT_LE(pool->_free_chunks[0]->push_us, pool->_free_chunks[1]->push_us);
        EXPECT_LE(pool->_free_chunks[1]->push_us, pool->_free_chunks[2]->push_us);
        pool->_free_chunks[0]->push_us -= 2000000;
    }
    EXPECT_EQ(4u, butil::process_idle_objects<IdleObject>(1000000, 1, process));
    EXPECT_EQ(0u, butil::process_idle_objects<IdleObject>(1000000, 64, process));
    // Whole chunks may overshoot the budget by fewer than FREE_CHUNK_NITEM.
    EXPECT_EQ(8u, butil::process_idle_objects<IdleObject>(0, 5, process));
    EXPECT_EQ(0u, butil::process_idle_objects<IdleObject>(0, 64, process));
    EXPECT_EQ(12u, calls);
    IdleObject* local = butil::get_object<IdleObject>();
    EXPECT_FALSE(local->processed);
    butil::return_object(local);
    check_count();
    // TearDown drains both global lists and destroys every object exactly once.
}

TEST_F(ObjectPoolIdleTest, reclaim_moves_chunks_to_dormant_and_reuses) {
    fill(13);  // Three global chunks and one TLS object.
    IdlePool* pool = IdlePool::singleton();
    size_t calls = 0;
    auto reclaim = [&calls](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->in_use.load());
        EXPECT_FALSE(obj->processed);
        obj->processed = true;
        ++calls;
    };
    EXPECT_EQ(12u, butil::reclaim_idle_objects<IdleObject>(0, 64, reclaim));
    EXPECT_EQ(12u, calls);
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        EXPECT_EQ(0u, pool->_free_chunks.size());
        EXPECT_EQ(0u, pool->_cold_chunks.size());
        EXPECT_EQ(3u, pool->_dormant_chunks.size());
    }
    check_count();
    // Reclaimed objects stay alive and are reused after regular/cold/TLS ones.
    std::vector<IdleObject*> held;
    for (int i = 0; i < 13; ++i) {
        IdleObject* obj = butil::get_object<IdleObject>();
        ASSERT_NE(nullptr, obj);
        held.push_back(obj);
    }
    EXPECT_EQ(13, idle_objects_alive.load());
    size_t processed = 0;
    for (IdleObject* obj : held) { processed += obj->processed; }
    EXPECT_EQ(12u, processed);
    for (IdleObject* obj : held) { butil::return_object(obj); }
    check_count();
}

TEST_F(ObjectPoolIdleTest, prefer_unprocessed_and_reuse_without_construction) {
    fill(13);
    auto process = [](IdleObject* obj) noexcept { obj->processed = true; };
    EXPECT_EQ(12u, butil::process_idle_objects<IdleObject>(0, 64, process));
    std::vector<IdleObject*> held;
    for (int i = 0; i < 5; ++i) {
        held.push_back(butil::get_object<IdleObject>());
        held.back()->processed = false;
    }
    for (IdleObject* obj : held) { butil::return_object(obj); }
    held.clear();
    // The five returned objects (TLS + global) precede the eight processed ones.
    for (int i = 0; i < 13; ++i) {
        IdleObject* obj = butil::get_object<IdleObject>();
        EXPECT_EQ(i >= 5, obj->processed);
        held.push_back(obj);
    }
    EXPECT_EQ(13, idle_objects_alive.load());
    for (IdleObject* obj : held) { butil::return_object(obj); }
    check_count();
}

TEST_F(ObjectPoolIdleTest, zero_cache_does_not_publish_empty_chunks) {
    idle_chunk_size = 0;
    fill(9);
    auto process = [](IdleObject*) noexcept {};
    EXPECT_EQ(8u, butil::process_idle_objects<IdleObject>(0, 64, process));
    EXPECT_EQ(0u, butil::process_idle_objects<IdleObject>(0, 64, process));
    check_count();
}

TEST_F(ObjectPoolIdleTest, honors_item_budget_across_many_chunks) {
    idle_chunk_size = 1;
    fill(301);  // 300 global chunks and one TLS object.
    size_t calls = 0;
    auto process = [&calls](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->processed);
        obj->processed = true;
        ++calls;
    };
    EXPECT_EQ(200u, butil::process_idle_objects<IdleObject>(0, 200, process));
    EXPECT_EQ(200u, calls);
    check_count();
    EXPECT_EQ(100u, butil::process_idle_objects<IdleObject>(0, SIZE_MAX, process));
    EXPECT_EQ(300u, calls);
    EXPECT_EQ(0u, butil::process_idle_objects<IdleObject>(0, SIZE_MAX, process));
    check_count();
}

TEST_F(ObjectPoolIdleTest, out_of_order_process_keeps_cold_chunks_ordered) {
    fill(9);  // Two global chunks and one TLS object.
    IdlePool* pool = IdlePool::singleton();
    int64_t old_push_us = 0;
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        ASSERT_EQ(2u, pool->_free_chunks.size());
        old_push_us = pool->_free_chunks[1]->push_us - 1000000;
        pool->_free_chunks[0]->push_us = old_push_us;
    }
    std::atomic<bool> first_in_callback(false);
    std::atomic<bool> second_done(false);
    auto first = [&](IdleObject* obj) noexcept {
        first_in_callback = true;
        while (!second_done.load()) {
            std::this_thread::yield();
        }
        obj->processed = true;
    };
    std::thread processor([&] {
        EXPECT_EQ(4u, butil::process_idle_objects<IdleObject>(0, 4, first));
    });
    while (!first_in_callback.load()) {
        std::this_thread::yield();
    }
    auto second = [](IdleObject* obj) noexcept { obj->processed = true; };
    EXPECT_EQ(4u, butil::process_idle_objects<IdleObject>(0, 4, second));
    second_done = true;
    processor.join();
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        ASSERT_EQ(2u, pool->_cold_chunks.size());
        EXPECT_LE(pool->_cold_chunks[0]->push_us,
                  pool->_cold_chunks[1]->push_us);
    }
    // Reclaiming only the older chunk must not stop at the newer one.
    int64_t idle_us =
        butil::monotonic_time_us() - (old_push_us + 500000);
    ASSERT_GT(idle_us, 0);
    size_t calls = 0;
    auto reclaim = [&calls](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->in_use.load());
        ++calls;
    };
    EXPECT_EQ(4u, butil::reclaim_idle_objects<IdleObject>(
                      idle_us, 64, reclaim));
    EXPECT_EQ(4u, calls);
    check_count();
}

TEST_F(ObjectPoolIdleTest, retire_moves_matching_local_objects_to_dormant) {
    fill(9);  // Two global chunks and one TLS object.
    IdlePool* pool = IdlePool::singleton();
    // Take everything so the TLS cache can be filled in a known order.
    std::vector<IdleObject*> held;
    for (int i = 0; i < 9; ++i) {
        held.push_back(butil::get_object<IdleObject>());
    }
    ASSERT_TRUE(butil::local_pool_free_empty<IdleObject>());
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        ASSERT_EQ(0u, pool->_free_chunks.size());
    }
    // TLS holds [0..3]; 1 and 3 are "unusable", like unmapped stacks.
    held[1]->processed = true;
    held[3]->processed = true;
    held[4]->processed = true;
    for (int i = 0; i < 4; ++i) {
        ASSERT_EQ(0, butil::return_object(held[i]));
    }
    size_t calls = 0;
    auto unusable = [&calls](IdleObject* obj) noexcept {
        ++calls;
        return obj->processed;
    };
    ASSERT_EQ(0, butil::retire_local_objects(held[4], unusable));
    EXPECT_EQ(4u, calls);
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        EXPECT_EQ(0u, pool->_free_chunks.size());
        EXPECT_EQ(0u, pool->_cold_chunks.size());
        ASSERT_EQ(1u, pool->_dormant_chunks.size());
        ASSERT_EQ(3u, pool->_dormant_chunks[0]->nfree);
    }
    check_count();
    // A usable object returned to the global pool by another thread is
    // preferred over retired ones once the usable TLS objects are gone.
    std::thread other([&] {
        ASSERT_EQ(0, butil::return_object(held[5]));
        butil::clear_objects<IdleObject>();  // Flush TLS to the global pool.
    });
    other.join();
    EXPECT_EQ(held[2], butil::get_object<IdleObject>());
    EXPECT_EQ(held[0], butil::get_object<IdleObject>());
    EXPECT_EQ(held[5], butil::get_object<IdleObject>());
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(butil::get_object<IdleObject>()->processed);
    }
    for (IdleObject* obj : held) { obj->processed = false; }
    for (IdleObject* obj : held) { butil::return_object(obj); }
    check_count();
}

TEST_F(ObjectPoolIdleTest, retire_full_local_cache_splits_chunks) {
    // FREE_CHUNK_NITEM objects in TLS plus one more must not form a global
    // chunk larger than a FreeChunk.
    ASSERT_EQ(4u, IdlePool::FREE_CHUNK_NITEM);
    std::vector<IdleObject*> held;
    for (int i = 0; i < 5; ++i) {
        held.push_back(butil::get_object<IdleObject>());
        held.back()->processed = true;
    }
    for (int i = 0; i < 4; ++i) {
        ASSERT_EQ(0, butil::return_object(held[i]));
    }
    auto all = [](IdleObject*) noexcept { return true; };
    ASSERT_EQ(0, butil::retire_local_objects(held[4], all));
    EXPECT_TRUE(butil::local_pool_free_empty<IdleObject>());
    IdlePool* pool = IdlePool::singleton();
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        ASSERT_EQ(2u, pool->_dormant_chunks.size());
        size_t total = 0;
        for (auto* chunk : pool->_dormant_chunks) {
            EXPECT_LE(chunk->nfree, IdlePool::FREE_CHUNK_NITEM);
            total += chunk->nfree;
        }
        EXPECT_EQ(5u, total);
    }
    check_count();
    std::vector<IdleObject*> again;
    for (int i = 0; i < 5; ++i) {
        again.push_back(butil::get_object<IdleObject>());
        EXPECT_TRUE(again.back()->processed);
    }
    std::sort(held.begin(), held.end());
    std::sort(again.begin(), again.end());
    EXPECT_EQ(held, again);
    for (IdleObject* obj : again) {
        obj->processed = false;
        butil::return_object(obj);
    }
    check_count();
}

TEST_F(ObjectPoolIdleTest, reclaim_and_process_reject_invalid_arguments) {
    fill(13);
    IdlePool* pool = IdlePool::singleton();
    size_t calls = 0;
    auto cb = [&calls](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->in_use.load());
        EXPECT_FALSE(obj->processed);
        ++calls;
    };
    EXPECT_EQ(0u, butil::process_idle_objects<IdleObject>(-1, 64, cb));
    EXPECT_EQ(0u, butil::process_idle_objects<IdleObject>(0, 0, cb));
    EXPECT_EQ(0u, butil::reclaim_idle_objects<IdleObject>(-1, 64, cb));
    EXPECT_EQ(0u, butil::reclaim_idle_objects<IdleObject>(0, 0, cb));
    EXPECT_EQ(0u, calls);
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        EXPECT_EQ(3u, pool->_free_chunks.size());
        EXPECT_EQ(0u, pool->_cold_chunks.size());
        EXPECT_EQ(0u, pool->_dormant_chunks.size());
    }
    check_count();
}

TEST_F(ObjectPoolIdleTest, concurrent_borrow_return_and_process) {
    fill(1024);
    std::atomic<bool> stop(false);
    std::atomic<size_t> calls(0);
    auto process = [&calls](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->in_use.exchange(true));
        obj->processed = true;
        EXPECT_TRUE(obj->in_use.exchange(false));
        ++calls;
    };
    std::thread processor([&] {
        // Run at least once: the workers may finish before this is scheduled.
        do {
            butil::process_idle_objects<IdleObject>(0, 32, process);
            check_count();
            std::this_thread::yield();
        } while (!stop.load());
    });
    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i) {
        workers.emplace_back([] {
            for (int j = 0; j < 1000; ++j) {
                IdleObject* held[16];
                for (IdleObject*& obj : held) {
                    obj = butil::get_object<IdleObject>();
                    EXPECT_FALSE(obj->in_use.exchange(true));
                    obj->processed = false;
                }
                for (IdleObject* obj : held) {
                    EXPECT_TRUE(obj->in_use.exchange(false));
                    butil::return_object(obj);
                }
            }
        });
    }
    for (std::thread& worker : workers) { worker.join(); }
    stop = true;
    processor.join();
    EXPECT_GT(calls.load(), 0u);
    EXPECT_EQ(1024, idle_objects_alive.load());
    check_count();
}

TEST_F(ObjectPoolIdleTest, reclaim_respects_idle_time_budget_and_oldest_first) {
    fill(13);  // Three global chunks and one TLS object.
    IdlePool* pool = IdlePool::singleton();
    int64_t now = butil::monotonic_time_us();
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        ASSERT_EQ(3u, pool->_free_chunks.size());
        pool->_free_chunks[0]->push_us = now - 3000000;
        pool->_free_chunks[1]->push_us = now - 2000000;
        pool->_free_chunks[2]->push_us = now - 1000000;
    }
    size_t calls = 0;
    auto reclaim = [&calls](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->in_use.load());
        EXPECT_FALSE(obj->processed);
        obj->processed = true;
        ++calls;
    };
    // No chunk is old enough.
    EXPECT_EQ(0u, butil::reclaim_idle_objects<IdleObject>(
                      5000000, 64, reclaim));
    // Budget smaller than a chunk still takes one whole chunk, oldest first.
    EXPECT_EQ(4u, butil::reclaim_idle_objects<IdleObject>(1000000, 1, reclaim));
    EXPECT_EQ(4u, calls);
    // The remaining two chunks are not old enough for a 2.5s timeout.
    EXPECT_EQ(0u, butil::reclaim_idle_objects<IdleObject>(2500000, 64, reclaim));
    // Both remaining chunks fit in the budget.
    EXPECT_EQ(8u, butil::reclaim_idle_objects<IdleObject>(1000000, 64, reclaim));
    EXPECT_EQ(12u, calls);
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        EXPECT_EQ(0u, pool->_free_chunks.size());
        EXPECT_EQ(0u, pool->_cold_chunks.size());
        EXPECT_EQ(3u, pool->_dormant_chunks.size());
    }
    check_count();
}

TEST_F(ObjectPoolIdleTest, reclaim_orders_free_and_cold_chunks_together) {
    fill(13);  // Three global chunks and one TLS object.
    IdlePool* pool = IdlePool::singleton();
    size_t processed_calls = 0;
    auto process = [&processed_calls](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->in_use.load());
        EXPECT_FALSE(obj->processed);
        obj->processed = true;
        ++processed_calls;
    };
    // Move the oldest free chunk to the cold list.
    EXPECT_EQ(4u, butil::process_idle_objects<IdleObject>(0, 4, process));
    ASSERT_EQ(4u, processed_calls);
    int64_t now = butil::monotonic_time_us();
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        ASSERT_EQ(1u, pool->_cold_chunks.size());
        ASSERT_EQ(2u, pool->_free_chunks.size());
        pool->_cold_chunks[0]->push_us = now - 3000000;
        pool->_free_chunks[0]->push_us = now - 2000000;
        pool->_free_chunks[1]->push_us = now - 1000000;
    }
    std::vector<IdleObject*> reclaimed;
    auto reclaim = [&reclaimed](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->in_use.load());
        reclaimed.push_back(obj);
    };
    // The cold chunk is older than every free chunk and is taken first.
    EXPECT_EQ(4u, butil::reclaim_idle_objects<IdleObject>(
                      2500000, 64, reclaim));
    ASSERT_EQ(4u, reclaimed.size());
    for (IdleObject* obj : reclaimed) {
        EXPECT_TRUE(obj->processed);
    }
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        EXPECT_EQ(0u, pool->_cold_chunks.size());
        EXPECT_EQ(2u, pool->_free_chunks.size());
        EXPECT_EQ(1u, pool->_dormant_chunks.size());
    }
    // Dormant chunks are not selected again until they are reused.
    EXPECT_EQ(8u, butil::reclaim_idle_objects<IdleObject>(0, 64, reclaim));
    EXPECT_EQ(12u, reclaimed.size());
    EXPECT_EQ(0u, butil::reclaim_idle_objects<IdleObject>(0, 64, reclaim));
    EXPECT_EQ(0u, butil::process_idle_objects<IdleObject>(0, 64, process));
    check_count();
}

TEST_F(ObjectPoolIdleTest, clear_objects_destroys_reclaimed_objects) {
    fill(13);
    auto reclaim = [](IdleObject*) noexcept {};
    EXPECT_EQ(12u, butil::reclaim_idle_objects<IdleObject>(0, 64, reclaim));
    check_count();
    butil::clear_objects<IdleObject>();
    EXPECT_EQ(0, idle_objects_alive.load());
    // TearDown clears the now empty pool and checks the live count again.
}

TEST_F(ObjectPoolIdleTest, concurrent_borrow_return_and_reclaim) {
    fill(1024);
    std::atomic<bool> stop(false);
    std::atomic<size_t> calls(0);
    auto reclaim = [&calls](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->in_use.exchange(true));
        obj->processed = true;
        EXPECT_TRUE(obj->in_use.exchange(false));
        ++calls;
    };
    std::thread reclaimer([&] {
        do {
            butil::reclaim_idle_objects<IdleObject>(0, 32, reclaim);
            check_count();
            std::this_thread::yield();
        } while (!stop.load());
    });
    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i) {
        workers.emplace_back([] {
            for (int j = 0; j < 1000; ++j) {
                IdleObject* held[16];
                for (IdleObject*& obj : held) {
                    obj = butil::get_object<IdleObject>();
                    EXPECT_FALSE(obj->in_use.exchange(true));
                    obj->processed = false;
                }
                for (IdleObject* obj : held) {
                    EXPECT_TRUE(obj->in_use.exchange(false));
                    butil::return_object(obj);
                }
            }
        });
    }
    for (std::thread& worker : workers) { worker.join(); }
    stop = true;
    reclaimer.join();
    EXPECT_GT(calls.load(), 0u);
    EXPECT_EQ(1024, idle_objects_alive.load());
    check_count();
}

TEST_F(ObjectPoolIdleTest, concurrent_process_and_reclaim_keep_cold_chunks_ordered) {
    fill(1024);
    std::atomic<bool> stop(false);
    std::atomic<size_t> calls(0);
    auto process = [&calls](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->in_use.exchange(true));
        obj->processed = true;
        EXPECT_TRUE(obj->in_use.exchange(false));
        ++calls;
    };
    auto reclaim = [&calls](IdleObject* obj) noexcept {
        EXPECT_FALSE(obj->in_use.exchange(true));
        obj->processed = true;
        EXPECT_TRUE(obj->in_use.exchange(false));
        ++calls;
    };
    IdlePool* pool = IdlePool::singleton();
    std::thread processor([&] {
        do {
            butil::process_idle_objects<IdleObject>(0, 16, process);
            check_count();
            std::this_thread::yield();
        } while (!stop.load());
    });
    std::thread reclaimer([&] {
        do {
            butil::reclaim_idle_objects<IdleObject>(0, 16, reclaim);
            check_count();
            std::this_thread::yield();
        } while (!stop.load());
    });
    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i) {
        workers.emplace_back([] {
            for (int j = 0; j < 500; ++j) {
                IdleObject* held[8];
                for (IdleObject*& obj : held) {
                    obj = butil::get_object<IdleObject>();
                    EXPECT_FALSE(obj->in_use.exchange(true));
                    obj->processed = false;
                }
                for (IdleObject* obj : held) {
                    EXPECT_TRUE(obj->in_use.exchange(false));
                    butil::return_object(obj);
                }
            }
        });
    }
    for (std::thread& worker : workers) { worker.join(); }
    stop = true;
    processor.join();
    reclaimer.join();
    EXPECT_GT(calls.load(), 0u);
    EXPECT_EQ(1024, idle_objects_alive.load());
    {
        BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
        for (size_t i = 1; i < pool->_cold_chunks.size(); ++i) {
            EXPECT_LE(pool->_cold_chunks[i - 1]->push_us,
                      pool->_cold_chunks[i]->push_us);
        }
        for (size_t i = 1; i < pool->_free_chunks.size(); ++i) {
            EXPECT_LE(pool->_free_chunks[i - 1]->push_us,
                      pool->_free_chunks[i]->push_us);
        }
    }
    check_count();
}
}  // namespace
