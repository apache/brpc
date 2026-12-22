// Copyright 2014 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <unordered_set>
#include <vector>

#include "bthread/list_of_abafree_id.h"

namespace bthread {
// define TestId
struct TestIdTraits {
    static const size_t BLOCK_SIZE = 16;
    static const size_t MAX_ENTRIES = 1000;
    static const size_t INIT_GC_SIZE = 100;
    static const int ID_INIT = 0xFF;
    static std::unordered_set<int> id_set;
    static bool exists(int id) { return id_set.count(id) > 0; }
};

std::unordered_set<int> TestIdTraits::id_set;

TEST(AbaListTest, TestGc) {
    ListOfABAFreeId<int, TestIdTraits> aba_list;

    size_t wait_seq = 0;
    for (size_t i = 0; i < 1000000; i++) {
        size_t cnts[1];
        aba_list.get_sizes(cnts, 1);
        if (wait_seq > cnts[0] + 1) {
            wait_seq = 0;
            TestIdTraits::id_set.clear();
        }
        EXPECT_EQ(aba_list.add(i), 0);
        if (TestIdTraits::id_set.size() < 4) {
            TestIdTraits::id_set.insert(i);
        } else {
            wait_seq++;
        }
    }
    size_t cnts[1];
    aba_list.get_sizes(cnts, 1);
    EXPECT_EQ(cnts[0], (size_t)96);
    TestIdTraits::id_set.clear();
}

void VerifyGcPreservesAddedIds(bool churn) {
    TestIdTraits::id_set.clear();
    ListOfABAFreeId<int, TestIdTraits> aba_list;
    std::vector<int> accepted;
    unsigned int seed = 12345;
    size_t max_cap = 0;
    const size_t max_entries = TestIdTraits::MAX_ENTRIES;
    const size_t max_live = TestIdTraits::MAX_ENTRIES - TestIdTraits::BLOCK_SIZE * 2;
    for (int id = 1000; id < 2000; ++id) {
        size_t before_cap = 0;
        aba_list.get_sizes(&before_cap, 1);
        ASSERT_LE(before_cap, max_entries);
        if (before_cap > max_cap) {
            max_cap = before_cap;
        }
        TestIdTraits::id_set.insert(id);
        int rc = aba_list.add(id);
        if (rc == EAGAIN) {
            TestIdTraits::id_set.erase(id);
            ASSERT_GT(TestIdTraits::id_set.size(), max_live)
                    << "unexpected early EAGAIN at id=" << id
                    << ", live=" << TestIdTraits::id_set.size()
                    << ", before_cap=" << before_cap;
            continue;
        }
        ASSERT_EQ(rc, 0) << "unexpected add() failure at id=" << id
                         << ", before_cap=" << before_cap;
        accepted.push_back(id);
        if (churn && (rand_r(&seed) % 4 == 0) && !accepted.empty()) {
            TestIdTraits::id_set.erase(accepted[rand_r(&seed) % accepted.size()]);
        }
        std::unordered_set<int> seen;
        aba_list.apply([&](int x) { seen.insert(x); });
        for (int a : accepted) {
            if (TestIdTraits::id_set.count(a) > 0) {
                ASSERT_EQ(seen.count(a), 1u) << "lost live id=" << a << " after add(" << id << ")";
            }
        }
    }
    const size_t init_gc_size = TestIdTraits::INIT_GC_SIZE;
    EXPECT_GT(max_cap, init_gc_size);
    EXPECT_LE(max_cap, max_entries);
    if (!churn) {
        EXPECT_GT(accepted.size(), max_live);
    }
    TestIdTraits::id_set.clear();
}

TEST(AbaListTest, TestGcPreservesAddedIds) {
    VerifyGcPreservesAddedIds(false);
    VerifyGcPreservesAddedIds(true);
}

namespace {

struct MockIdState {
    std::unordered_set<uint64_t> alive;
    std::unordered_set<uint64_t> expire_after_first_check;
    uint64_t exists_calls = 0;

    void reset() {
        alive.clear();
        expire_after_first_check.clear();
        exists_calls = 0;
    }

    bool check(uint64_t id) {
        ++exists_calls;
        if (alive.find(id) == alive.end()) {
            return false;
        }
        auto it = expire_after_first_check.find(id);
        if (it != expire_after_first_check.end()) {
            expire_after_first_check.erase(it);
            alive.erase(id);
        }
        return true;
    }
};

MockIdState g_prod_state;

// Matches src/bthread/id.cpp IdTraits constants (MAX_ENTRIES = 100000).
struct ProdIdTraits {
    static const size_t BLOCK_SIZE = 63;
    static const size_t MAX_ENTRIES = 100000;
    static const size_t INIT_GC_SIZE = 4096;
    static const uint64_t ID_INIT = 0;
    static bool exists(uint64_t id) { return g_prod_state.check(id); }
};

MockIdState g_equal_gc_state;

// Matches TidTraits shape where INIT_GC_SIZE == MAX_ENTRIES.
struct EqualGcMaxTraits {
    static const size_t BLOCK_SIZE = 63;
    static const size_t MAX_ENTRIES = 4096;
    static const size_t INIT_GC_SIZE = 4096;
    static const uint64_t ID_INIT = 0;
    static bool exists(uint64_t id) { return g_equal_gc_state.check(id); }
};

MockIdState g_small_state;

struct SmallTraits {
    static const size_t BLOCK_SIZE = 63;
    static const size_t MAX_ENTRIES = 1000;
    static const size_t INIT_GC_SIZE = 256;
    static const uint64_t ID_INIT = 0;
    static bool exists(uint64_t id) { return g_small_state.check(id); }
};

template <typename List>
size_t ListCapacity(List& list) {
    size_t sz = 0;
    const size_t n = list.get_sizes(&sz, 1);
    return n == 1 ? sz : 0;
}

template <typename List>
std::unordered_set<uint64_t> CollectLive(List& list) {
    std::unordered_set<uint64_t> out;
    list.apply([&](uint64_t id) { out.insert(id); });
    return out;
}

bool GrowPastInitGcWithoutGc(ListOfABAFreeId<uint64_t, SmallTraits>& list,
                             MockIdState& state,
                             uint64_t& next_id) {
    std::vector<uint64_t> barriers;
    while (ListCapacity(list) <= SmallTraits::INIT_GC_SIZE) {
        size_t cap_before = ListCapacity(list);
        for (int i = 0; i < 4; ++i) {
            uint64_t id = next_id++;
            state.alive.insert(id);
            barriers.push_back(id);
            if (list.add(id) != 0) {
                return false;
            }
        }
        bool grew = (ListCapacity(list) > cap_before);
        size_t sweep_limit = cap_before + 64;
        for (size_t i = 0; !grew && i < sweep_limit; ++i) {
            uint64_t id = next_id++;
            state.alive.insert(id);
            if (list.add(id) != 0) {
                return false;
            }
            state.alive.erase(id);
            if (ListCapacity(list) > cap_before) {
                grew = true;
            }
        }
        for (uint64_t id : barriers) {
            state.alive.erase(id);
        }
        barriers.clear();
        if (!grew) {
            return false;
        }
    }
    return true;
}

} // namespace

TEST(AbaListTest, TestDenseGcPreservesLiveIds) {
    g_prod_state.reset();
    ListOfABAFreeId<uint64_t, ProdIdTraits> list;
    const size_t max_entries = ProdIdTraits::MAX_ENTRIES;
    const size_t padding_limit = (max_entries - 2 * ProdIdTraits::BLOCK_SIZE) / 2;
    bool dense_gc = false;
    for (uint64_t id = 1; id <= max_entries; ++id) {
        g_prod_state.alive.insert(id);
        const uint64_t before = g_prod_state.exists_calls;
        ASSERT_EQ(0, list.add(id));
        ASSERT_LE(ListCapacity(list), max_entries);
        // All previous IDs are live. A full scan checks each one, whereas
        // filling an empty slot or adding a block takes at most four probes.
        if (id - 1 > padding_limit && g_prod_state.exists_calls - before >= id - 1) {
            dense_gc = true;
            EXPECT_EQ(g_prod_state.alive, CollectLive(list));
            break;
        }
    }
    EXPECT_TRUE(dense_gc);
    g_prod_state.reset();
}

TEST(AbaListTest, TestDenseGcReusesExpiredSlots) {
    g_prod_state.reset();
    ListOfABAFreeId<uint64_t, ProdIdTraits> list;
    // Dense compaction of 99854 live IDs leaves 64 slots, with capacity
    // 99918 already above the maximum GC threshold of 99874.
    const size_t retained = 99854;
    for (uint64_t id = 1; id <= retained; ++id) {
        g_prod_state.alive.insert(id);
        ASSERT_EQ(0, list.add(id));
    }
    const size_t capacity = ListCapacity(list);
    ASSERT_GT(capacity, ProdIdTraits::MAX_ENTRIES - 2 * ProdIdTraits::BLOCK_SIZE);
    const uint64_t before = g_prod_state.exists_calls;
    uint64_t next_id = retained + 1;
    for (size_t i = 0; i < 1024; ++i) {
        const uint64_t id = next_id++;
        g_prod_state.alive.insert(id);
        ASSERT_EQ(0, list.add(id));
        g_prod_state.alive.erase(id);
    }
    // Allow one full GC plus bounded probing, not a full GC every 64 adds.
    EXPECT_LT(g_prod_state.exists_calls - before, 2 * retained);
    EXPECT_EQ(capacity, ListCapacity(list));
    EXPECT_EQ(g_prod_state.alive, CollectLive(list));

    // Reusing the same block must not prevent a shrinking GC after a drain.
    g_prod_state.alive.clear();
    for (int i = 0; i < 4; ++i) {
        const uint64_t id = next_id++;
        g_prod_state.alive.insert(id);
        ASSERT_EQ(0, list.add(id));
    }
    for (size_t i = 0; i < 2 * capacity && ListCapacity(list) == capacity; ++i) {
        const uint64_t id = next_id++;
        g_prod_state.alive.insert(id);
        ASSERT_EQ(0, list.add(id));
        g_prod_state.alive.erase(id);
    }
    EXPECT_LT(ListCapacity(list), capacity);
    EXPECT_EQ(g_prod_state.alive, CollectLive(list));
    g_prod_state.reset();
}

TEST(AbaListTest, TestNoPermanentGcLockout) {
    g_prod_state.reset();
    ListOfABAFreeId<uint64_t, ProdIdTraits> list;
    const size_t max_entries = ProdIdTraits::MAX_ENTRIES;
    // Grow past the threshold cap before draining so the next collision
    // must trigger GC even after the adaptive threshold has increased.
    const size_t threshold_cap = max_entries - 2 * ProdIdTraits::BLOCK_SIZE;
    uint64_t next_id = 1;
    while (ListCapacity(list) <= threshold_cap && next_id <= max_entries) {
        uint64_t id = next_id++;
        g_prod_state.alive.insert(id);
        ASSERT_EQ(list.add(id), 0) << "failed at id=" << id;
        ASSERT_LE(ListCapacity(list), max_entries);
    }
    const size_t cap_after_spike = ListCapacity(list);
    ASSERT_GT(cap_after_spike, threshold_cap);
    EXPECT_EQ(g_prod_state.alive, CollectLive(list));

    // Drain the spike and keep 10 live entries; subsequent adds must trigger GC
    // and shrink capacity without returning EAGAIN.
    g_prod_state.alive.clear();
    std::vector<uint64_t> survivors;
    for (int i = 0; i < 10; ++i) {
        uint64_t id = next_id++;
        g_prod_state.alive.insert(id);
        survivors.push_back(id);
        ASSERT_EQ(list.add(id), 0);
    }
    const size_t sweep = cap_after_spike + 256;
    for (size_t i = 0; i < sweep; ++i) {
        uint64_t id = next_id++;
        g_prod_state.alive.insert(id);
        ASSERT_EQ(list.add(id), 0) << "unexpected EAGAIN during post-drain sweep at i=" << i
                                   << ", cap=" << ListCapacity(list);
        g_prod_state.alive.erase(id);
    }
    EXPECT_LT(ListCapacity(list), 10000u);
    auto remaining = CollectLive(list);
    EXPECT_EQ(remaining.size(), survivors.size());
    for (uint64_t id : survivors) {
        EXPECT_EQ(remaining.count(id), 1u);
    }
    g_prod_state.reset();
}

TEST(AbaListTest, TestGcWorksWhenInitGcEqualsMaxEntries) {
    g_equal_gc_state.reset();
    ListOfABAFreeId<uint64_t, EqualGcMaxTraits> list;
    const size_t max_entries = EqualGcMaxTraits::MAX_ENTRIES;
    const size_t max_gc_size = EqualGcMaxTraits::MAX_ENTRIES - EqualGcMaxTraits::BLOCK_SIZE * 2;

    // Grow past max_gc_size when INIT_GC_SIZE == MAX_ENTRIES (TidTraits shape).
    // Previously, MAX_ENTRIES short-circuited before INIT_GC_SIZE so GC never ran.
    uint64_t next_id = 1;
    for (int i = 0; i < 3970; ++i) {
        uint64_t id = next_id++;
        g_equal_gc_state.alive.insert(id);
        ASSERT_EQ(list.add(id), 0) << "failed at i=" << i << ", cap=" << ListCapacity(list);
        ASSERT_LE(ListCapacity(list), max_entries);
    }
    const size_t cap_after_spike = ListCapacity(list);
    EXPECT_GT(cap_after_spike, max_gc_size);
    EXPECT_LE(cap_after_spike, max_entries);
    EXPECT_EQ(CollectLive(list).size(), 3970u);

    // Drain and verify GC reclaims blocks instead of returning EAGAIN.
    g_equal_gc_state.alive.clear();
    for (int i = 0; i < 10; ++i) {
        uint64_t id = next_id++;
        g_equal_gc_state.alive.insert(id);
        ASSERT_EQ(list.add(id), 0);
    }
    for (size_t i = 0; i < cap_after_spike + 256; ++i) {
        uint64_t id = next_id++;
        g_equal_gc_state.alive.insert(id);
        ASSERT_EQ(list.add(id), 0) << "failed after drain at i=" << i
                                   << ", cap=" << ListCapacity(list);
        g_equal_gc_state.alive.erase(id);
    }
    EXPECT_LT(ListCapacity(list), 512u);
    EXPECT_EQ(CollectLive(list).size(), 10u);
    g_equal_gc_state.reset();
}

TEST(AbaListTest, TestSaturationCooldownAndRecovery) {
    g_small_state.reset();
    ListOfABAFreeId<uint64_t, SmallTraits> list;
    const size_t max_entries = SmallTraits::MAX_ENTRIES;
    const size_t max_live = SmallTraits::MAX_ENTRIES - SmallTraits::BLOCK_SIZE * 2;

    uint64_t next_id = 1;
    bool hit_eagain = false;
    for (int i = 0; i < 1200; ++i) {
        uint64_t id = next_id++;
        g_small_state.alive.insert(id);
        int rc = list.add(id);
        ASSERT_LE(ListCapacity(list), max_entries);
        if (rc == EAGAIN) {
            g_small_state.alive.erase(id);
            hit_eagain = true;
            break;
        }
        ASSERT_EQ(rc, 0);
    }
    ASSERT_TRUE(hit_eagain);
    EXPECT_GT(g_small_state.alive.size(), max_live);

    // During cooldown, repeated EAGAIN must not perform full-list GC scans.
    const uint64_t calls_before = g_small_state.exists_calls;
    constexpr int kCooldownCalls = 50;
    for (int i = 0; i < kCooldownCalls; ++i) {
        uint64_t id = next_id++;
        g_small_state.alive.insert(id);
        EXPECT_EQ(list.add(id), EAGAIN);
        g_small_state.alive.erase(id);
    }
    const uint64_t calls_during = g_small_state.exists_calls - calls_before;
    EXPECT_LE(calls_during, static_cast<uint64_t>(kCooldownCalls * 4));

    // Expire most entries while keeping 4 consecutive live entries at the cursor
    // so recovery requires GC after cooldown elapses.
    g_small_state.alive.clear();
    std::this_thread::sleep_for(std::chrono::milliseconds(220));

    bool shrunk = false;
    const size_t cap_before_recovery = ListCapacity(list);
    for (int i = 0; i < 4; ++i) {
        uint64_t id = next_id++;
        g_small_state.alive.insert(id);
        ASSERT_EQ(list.add(id), 0);
    }
    for (size_t i = 0; i < cap_before_recovery + 128; ++i) {
        uint64_t id = next_id++;
        g_small_state.alive.insert(id);
        ASSERT_EQ(list.add(id), 0);
        g_small_state.alive.erase(id);
        if (ListCapacity(list) < cap_before_recovery) {
            shrunk = true;
            break;
        }
    }
    EXPECT_TRUE(shrunk);
    EXPECT_EQ(CollectLive(list).size(), 4u);
    g_small_state.reset();
}

TEST(AbaListTest, TestNextGcSizeNoUnderflow) {
    g_small_state.reset();
    ListOfABAFreeId<uint64_t, SmallTraits> list;
    size_t expanded_capacity = 0;
    for (uint64_t id = 1; id <= SmallTraits::MAX_ENTRIES; ++id) {
        g_small_state.alive.insert(id);
        const size_t capacity = ListCapacity(list);
        const uint64_t before = g_small_state.exists_calls;
        ASSERT_EQ(list.add(id), 0);
        const uint64_t probes = g_small_state.exists_calls - before;
        if (expanded_capacity == 0 && probes > 4) {
            expanded_capacity = ListCapacity(list);
            ASSERT_GT(expanded_capacity, capacity);
        } else if (expanded_capacity != 0 && id == expanded_capacity + 1) {
            // At the first collision after GC (currently add #694), unsigned
            // underflow would leave the old threshold and force another scan.
            EXPECT_EQ(4u, probes);
            EXPECT_EQ(expanded_capacity + SmallTraits::BLOCK_SIZE, ListCapacity(list));
            g_small_state.reset();
            return;
        }
    }
    FAIL() << "No collision after the first expanding GC";
}

TEST(AbaListTest, TestNextGcSizeDecays) {
    g_small_state.reset();
    ListOfABAFreeId<uint64_t, SmallTraits> list;
    const size_t init_gc_size = SmallTraits::INIT_GC_SIZE;
    const size_t block_size = SmallTraits::BLOCK_SIZE;
    // Grow the threshold, then drain and run low-concurrency waves.
    uint64_t next_id = 1;
    for (int i = 0; i < 700; ++i) {
        uint64_t id = next_id++;
        g_small_state.alive.insert(id);
        ASSERT_EQ(list.add(id), 0);
    }
    g_small_state.alive.clear();

    size_t final_wave_peak = 0;
    for (int wave = 0; wave < 10; ++wave) {
        std::vector<uint64_t> sticky;
        for (int i = 0; i < 4; ++i) {
            uint64_t id = next_id++;
            g_small_state.alive.insert(id);
            sticky.push_back(id);
            ASSERT_EQ(list.add(id), 0);
        }
        size_t wave_peak = 0;
        for (int i = 0; i < 1200; ++i) {
            uint64_t id = next_id++;
            g_small_state.alive.insert(id);
            ASSERT_EQ(list.add(id), 0);
            size_t cap = ListCapacity(list);
            if (cap > wave_peak) {
                wave_peak = cap;
            }
            g_small_state.alive.erase(id);
        }
        for (uint64_t id : sticky) {
            g_small_state.alive.erase(id);
        }
        final_wave_peak = wave_peak;
    }
    EXPECT_LE(final_wave_peak, init_gc_size + block_size * 2);
    g_small_state.reset();
}

TEST(AbaListTest, TestGcWithZeroLiveEntries) {
    g_small_state.reset();
    ListOfABAFreeId<uint64_t, SmallTraits> list;
    const size_t block_size = SmallTraits::BLOCK_SIZE;

    uint64_t next_id = 1;
    ASSERT_TRUE(GrowPastInitGcWithoutGc(list, g_small_state, next_id));
    const size_t cap_before = ListCapacity(list);

    // 4 barrier IDs expire immediately after the 4-slot probe checks them,
    // so live_count == 0 when gc() runs.
    for (int i = 0; i < 4; ++i) {
        uint64_t id = next_id++;
        g_small_state.alive.insert(id);
        g_small_state.expire_after_first_check.insert(id);
        ASSERT_EQ(list.add(id), 0);
    }

    bool gc_ran = false;
    uint64_t trigger_id = 0;
    for (size_t i = 0; i < cap_before + 64; ++i) {
        uint64_t id = next_id++;
        g_small_state.alive.insert(id);
        ASSERT_EQ(list.add(id), 0);
        if (ListCapacity(list) < cap_before) {
            gc_ran = true;
            trigger_id = id;
            break;
        }
        g_small_state.alive.erase(id);
    }
    ASSERT_TRUE(gc_ran);
    EXPECT_EQ(ListCapacity(list), block_size * 2);
    auto stored = CollectLive(list);
    ASSERT_EQ(stored.size(), 1u);
    EXPECT_EQ(stored.count(trigger_id), 1u);
    g_small_state.reset();
}
} // namespace bthread
