//  Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
//  This source code is licensed under the BSD-style license found in the
//  LICENSE file in the root directory of this source tree. An additional grant
//  of patent rights can be found in the PATENTS file in the same directory.
//
// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "butil/crc32c.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <memory>
#include <vector>

#include "butil/time.h"
#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#if !defined(MAP_ANON) && defined(MAP_ANONYMOUS)
#define MAP_ANON MAP_ANONYMOUS
#endif
#endif
#if defined(__aarch64__) && defined(__linux__)
#include <asm/hwcap.h>
#include <sys/auxv.h>
#ifndef HWCAP_PMULL
#define HWCAP_PMULL (1UL << 4)
#endif
#ifndef HWCAP_CRC32
#define HWCAP_CRC32 (1UL << 7)
#endif
#elif defined(__aarch64__) && defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace butil {
namespace crc32c {

#if defined(__aarch64__)
bool IsArm64Crc32CompiledForTest();
bool IsArm64PmullCompiledForTest();
bool IsArm64PmullSelectedForTest();
uint32_t Arm64ExtendCrc32ForTest(uint32_t crc, const char* buf, size_t size);
uint32_t Arm64ExtendCrc32PmullForTest(uint32_t crc, const char* buf,
                                      size_t size);
#endif

namespace {

bool IsBigEndianArm64() {
#if defined(__aarch64__) &&                                       \
    ((defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && \
      __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__) ||                  \
     defined(__AARCH64EB__) || defined(__ARM_BIG_ENDIAN) ||       \
     defined(__BIG_ENDIAN__))
  return true;
#else
  return false;
#endif
}

#if defined(__aarch64__)
bool IsRuntimeBigEndian() {
  const uint32_t probe = 0x01020304U;
  return reinterpret_cast<const uint8_t*>(&probe)[0] == 0x01U;
}
#endif

uint32_t ReferenceExtend(uint32_t init_crc, const char* data, size_t n) {
  uint32_t c = init_crc ^ 0xffffffffU;
  const uint8_t* p = reinterpret_cast<const uint8_t*>(data);
  for (size_t i = 0; i < n; ++i) {
    c ^= p[i];
    for (int bit = 0; bit < 8; ++bit) {
      c = (c >> 1) ^ ((c & 1U) ? 0x82f63b78U : 0U);
    }
  }
  return c ^ 0xffffffffU;
}

void VerifyAllExtendPaths(const char* mode, uint32_t seed, const char* buf,
                          size_t len, size_t offset) {
  const uint32_t expected = ReferenceExtend(seed, buf, len);
  ASSERT_EQ(expected, Extend(seed, buf, len))
      << mode << " len=" << len << " offset=" << offset << " seed=" << seed;
#if defined(__aarch64__)
  if (IsFastCrc32Supported()) {
    ASSERT_EQ(expected, Arm64ExtendCrc32ForTest(seed, buf, len))
        << mode << " len=" << len << " offset=" << offset << " seed=" << seed;
  }
  if (IsArm64PmullSelectedForTest()) {
    ASSERT_EQ(expected, Arm64ExtendCrc32PmullForTest(seed, buf, len))
        << mode << " len=" << len << " offset=" << offset << " seed=" << seed;
  }
#endif
}

}  // namespace

class CRC : public testing::Test { };

TEST_F(CRC, StandardResults) {
  // From rfc3720 section B.4.
  char buf[32];

  memset(buf, 0, sizeof(buf));
  ASSERT_EQ(0x8a9136aaU, Value(buf, sizeof(buf)));

  memset(buf, 0xff, sizeof(buf));
  ASSERT_EQ(0x62a8ab43U, Value(buf, sizeof(buf)));

  for (int i = 0; i < 32; i++) {
    buf[i] = static_cast<char>(i);
  }
  ASSERT_EQ(0x46dd794eU, Value(buf, sizeof(buf)));

  for (int i = 0; i < 32; i++) {
    buf[i] = static_cast<char>(31 - i);
  }
  ASSERT_EQ(0x113fdb5cU, Value(buf, sizeof(buf)));

  unsigned char data[48] = {
    0x01, 0xc0, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
    0x14, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x04, 0x00,
    0x00, 0x00, 0x00, 0x14,
    0x00, 0x00, 0x00, 0x18,
    0x28, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
  };
  ASSERT_EQ(0xd9963a56, Value(reinterpret_cast<char*>(data), sizeof(data)));
}

TEST_F(CRC, Values) {
  ASSERT_NE(Value("a", 1), Value("foo", 3));
}

TEST_F(CRC, Extend) {
  ASSERT_EQ(Value("hello world", 11),
            Extend(Value("hello ", 6), "world", 5));
}

TEST_F(CRC, ChunkIndependence) {
  if (IsBigEndianArm64()) {
    GTEST_SKIP() << "Big-endian ARM64 preserves legacy software CRC32C path";
  }
  const unsigned char data[20] = {
      0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a,
      0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14,
  };
  const char* bytes = reinterpret_cast<const char*>(data);
  const size_t chunk_sizes[] = {1, 2, 3, 4, 7, 8, 16};
  for (size_t len = 1; len <= sizeof(data); ++len) {
    const uint32_t expected = ReferenceExtend(0, bytes, len);
    ASSERT_EQ(expected, Value(bytes, len)) << "len=" << len;
    for (size_t ci = 0; ci < sizeof(chunk_sizes) / sizeof(chunk_sizes[0]);
         ++ci) {
      const size_t step = chunk_sizes[ci];
      uint32_t chained = 0;
      for (size_t pos = 0; pos < len; pos += step) {
        const size_t n = (pos + step <= len) ? step : (len - pos);
        chained = Extend(chained, bytes + pos, n);
      }
      ASSERT_EQ(expected, chained) << "len=" << len << " step=" << step;
    }
  }
}

TEST_F(CRC, BigEndianArm64LegacyCompatibility) {
#if !defined(__aarch64__)
  GTEST_SKIP() << "Real big-endian ARM64 legacy compatibility test";
#else
  if (!IsBigEndianArm64() || !IsRuntimeBigEndian()) {
    GTEST_SKIP() << "Real big-endian ARM64 legacy compatibility test";
  }
  EXPECT_FALSE(IsFastCrc32Supported());
  EXPECT_FALSE(IsArm64PmullSelectedForTest());

  // 16-byte-aligned vector from merge base: on real big-endian ARM64 where
  // build_config.h sets ARCH_CPU_LITTLE_ENDIAN=1, DecodeFixed32 loads the
  // first 4 bytes as 0x0a060000 and the next 4 bytes as 0x00000000, yielding
  // 0x5014f1f7U (versus 0x298dd05fU for standard little-endian CRC32C).
  alignas(16) const unsigned char data[8] = {
      0x0a, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  };
  ASSERT_EQ(0x5014f1f7U,
            Extend(0, reinterpret_cast<const char*>(data), sizeof(data)));
#endif
}

TEST_F(CRC, Mask) {
  uint32_t crc = Value("foo", 3);
  ASSERT_NE(crc, Mask(crc));
  ASSERT_NE(crc, Mask(Mask(crc)));
  ASSERT_EQ(crc, Unmask(Mask(crc)));
  ASSERT_EQ(crc, Unmask(Unmask(Mask(Mask(crc)))));
}

TEST_F(CRC, fast_is_on) {
  std::cout << "IsFastCrc32Supported=" << IsFastCrc32Supported() << std::endl;
#if defined(__aarch64__) && defined(__APPLE__)
  int val = 0;
  size_t len = sizeof(val);
  const bool sysctl_crc32 =
      (sysctlbyname("hw.optional.armv8_crc32", &val, &len, nullptr, 0) == 0 &&
       val != 0);
  EXPECT_EQ(IsArm64Crc32CompiledForTest() && sysctl_crc32,
            IsFastCrc32Supported());
  val = 0;
  len = sizeof(val);
  const bool sysctl_pmull = (sysctlbyname("hw.optional.arm.FEAT_PMULL", &val,
                                          &len, nullptr, 0) == 0 &&
                             val != 0);
  EXPECT_EQ(IsArm64PmullCompiledForTest() && sysctl_crc32 && sysctl_pmull,
            IsArm64PmullSelectedForTest());
#elif defined(__aarch64__) && defined(__linux__)
  const unsigned long hwcap = getauxval(AT_HWCAP);
  const bool hw_crc32 = (hwcap & HWCAP_CRC32) != 0;
  const bool hw_pmull = (hwcap & HWCAP_PMULL) != 0;
  EXPECT_EQ(IsArm64Crc32CompiledForTest() && hw_crc32, IsFastCrc32Supported());
  EXPECT_EQ(IsArm64PmullCompiledForTest() && hw_crc32 && hw_pmull,
            IsArm64PmullSelectedForTest());
#elif defined(__aarch64__)
  EXPECT_FALSE(IsFastCrc32Supported());
  EXPECT_FALSE(IsArm64PmullSelectedForTest());
#endif
}

TEST_F(CRC, UnalignedAndAllTailLengths) {
  if (IsBigEndianArm64()) {
    GTEST_SKIP() << "Big-endian ARM64 preserves legacy software CRC32C path";
  }
  std::vector<char> storage(16 + 512 + 16);
  for (size_t i = 0; i < storage.size(); ++i) {
    storage[i] = static_cast<char>((i * 131 + 17) & 0xff);
  }
  for (size_t align = 0; align < 16; ++align) {
    const char* base = storage.data() + align;
    for (size_t len = 0; len <= 512; ++len) {
      const uint32_t expected = ReferenceExtend(0, base, len);
      ASSERT_EQ(expected, Value(base, len))
          << "align=" << align << " len=" << len;
      if (len >= 2) {
        const size_t split = len / 3;
        const uint32_t part1 = Extend(0, base, split);
        const uint32_t chained = Extend(part1, base + split, len - split);
        ASSERT_EQ(expected, chained)
            << "align=" << align << " len=" << len << " split=" << split;
      }
    }
  }
}

TEST_F(CRC, LargeBuffersAndSeeds) {
  if (IsBigEndianArm64()) {
    GTEST_SKIP() << "Big-endian ARM64 preserves legacy software CRC32C path";
  }
  const size_t sizes[] = {191,  192,  193,  383,  384,  385,  1007,  1008,
                          1009, 1024, 3071, 3072, 3073, 4096, 16384, 65536};
  const uint32_t seeds[] = {0U, 1U, 0x12345678U, 0xdeadbeefU, 0xffffffffU};
  std::vector<char> storage(65536 + 32);
  uint32_t prng = 0x9e3779b9U;
  for (size_t i = 0; i < storage.size(); ++i) {
    prng ^= prng << 13;
    prng ^= prng >> 17;
    prng ^= prng << 5;
    storage[i] = static_cast<char>(prng & 0xff);
  }

  for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
    const size_t len = sizes[s];
    for (size_t align = 0; align < 16; ++align) {
      const char* buf = storage.data() + align;
      for (size_t k = 0; k < sizeof(seeds) / sizeof(seeds[0]); ++k) {
        const uint32_t seed = seeds[k];
        const uint32_t expected = ReferenceExtend(seed, buf, len);
        ASSERT_EQ(expected, Extend(seed, buf, len))
            << "len=" << len << " align=" << align << " seed=" << seed;
      }
    }
  }
}

TEST_F(CRC, TightBoundsAndAllArm64Paths) {
  if (IsBigEndianArm64()) {
    GTEST_SKIP() << "Big-endian ARM64 preserves legacy software CRC32C path";
  }
  const size_t lengths[] = {
      0,   1,   2,    3,    4,    5,    6,    7,    8,    9,    15,  16,  17,
      31,  32,  33,   63,   64,   65,   191,  192,  193,  335,  336, 337, 383,
      384, 385, 1007, 1008, 1009, 1199, 1200, 1201, 2015, 2016, 2017};
  const uint32_t seeds[] = {0U, 0x9e3779b9U, 0xffffffffU};
  for (size_t li = 0; li < sizeof(lengths) / sizeof(lengths[0]); ++li) {
    const size_t len = lengths[li];
    for (size_t align = 0; align < 16; ++align) {
      const size_t alloc_len = (align + len == 0) ? 1 : (align + len);
      std::unique_ptr<char[]> raw(new char[alloc_len]);
      for (size_t a = 0; a < align; ++a) {
        raw[a] = static_cast<char>(0xa5);
      }
      for (size_t i = 0; i < len; ++i) {
        raw[align + i] = static_cast<char>(((i * 131) + 17) & 0xff);
      }
      const char* base = raw.get() + align;
      for (size_t si = 0; si < sizeof(seeds) / sizeof(seeds[0]); ++si) {
        ASSERT_NO_FATAL_FAILURE(
            VerifyAllExtendPaths("tight", seeds[si], base, len, align));
      }
      for (size_t a = 0; a < align; ++a) {
        ASSERT_EQ(static_cast<char>(0xa5), raw[a])
            << "len=" << len << " align=" << align << " a=" << a;
      }
    }
  }
}

TEST_F(CRC, Arm64PmullStripeBoundaries) {
#if !defined(__aarch64__)
  GTEST_SKIP() << "ARM64-only PMULL backend test";
#else
  if (!IsArm64PmullSelectedForTest()) {
    GTEST_SKIP() << "ARM64 PMULL backend not selected on this target";
  }
  ASSERT_TRUE(IsArm64PmullSelectedForTest());

  // Cover short/stripe lengths plus the full contiguous [B - 1, B + 8] window
  // around every PMULL block threshold B so every misalignment (addr % 8 in
  // 0..7, consuming 0..7 preamble bytes) hits remaining == B - 1, B, and B + 1.
  std::vector<size_t> lengths = {0, 1, 7, 8, 15, 31, 63, 64, 65, 335, 336, 337};
  const size_t block_thresholds[] = {192, 384, 1008, 1200, 2016};
  for (size_t ti = 0;
       ti < sizeof(block_thresholds) / sizeof(block_thresholds[0]); ++ti) {
    const size_t threshold = block_thresholds[ti];
    for (size_t delta = 0; delta <= 9; ++delta) {
      lengths.push_back(threshold - 1 + delta);
    }
  }
  size_t max_len = 0;
  for (size_t li = 0; li < lengths.size(); ++li) {
    if (lengths[li] > max_len) {
      max_len = lengths[li];
    }
  }
  const uint32_t seeds[] = {0U, 0x9e3779b9U, 0xffffffffU};
  std::vector<char> storage(max_len + 16);
  for (size_t i = 0; i < storage.size(); ++i) {
    storage[i] = static_cast<char>(((i * 131) + 17) & 0xff);
  }
  for (size_t li = 0; li < lengths.size(); ++li) {
    const size_t len = lengths[li];
    for (size_t align = 0; align < 16; ++align) {
      const char* base = storage.data() + align;
      for (size_t si = 0; si < sizeof(seeds) / sizeof(seeds[0]); ++si) {
        const uint32_t seed = seeds[si];
        const uint32_t expected = ReferenceExtend(seed, base, len);
        ASSERT_EQ(expected, Extend(seed, base, len))
            << "len=" << len << " align=" << align << " seed=" << seed;
        ASSERT_EQ(expected, Arm64ExtendCrc32PmullForTest(seed, base, len))
            << "len=" << len << " align=" << align << " seed=" << seed;
      }
    }
  }
#endif
}

TEST_F(CRC, NullPointerZeroLength) {
  ASSERT_EQ(0U, Value(nullptr, 0));
  const uint32_t seeds[] = {0U, 0x12345678U, 0xffffffffU};
  for (size_t i = 0; i < sizeof(seeds) / sizeof(seeds[0]); ++i) {
    const uint32_t seed = seeds[i];
    ASSERT_EQ(seed, Extend(seed, nullptr, 0)) << "seed=" << seed;
#if defined(__aarch64__)
    if (IsFastCrc32Supported()) {
      ASSERT_EQ(seed, Arm64ExtendCrc32ForTest(seed, nullptr, 0))
          << "seed=" << seed;
    }
    if (IsArm64PmullSelectedForTest()) {
      ASSERT_EQ(seed, Arm64ExtendCrc32PmullForTest(seed, nullptr, 0))
          << "seed=" << seed;
    }
#endif
  }
}

TEST_F(CRC, GuardPageAndWideMisalignment) {
  if (IsBigEndianArm64()) {
    GTEST_SKIP() << "Big-endian ARM64 preserves legacy software CRC32C path";
  }
  const uint32_t seeds[] = {0U, 0x9e3779b9U, 0xffffffffU};
  struct FreeDeleter {
    void operator()(void* p) const { std::free(p); }
  };

  // Part A: Wide misalignment (0..63) with exact-sized malloc buffers.
  const size_t malloc_lengths[] = {0,    1,    7,    8,    15,  31,
                                   63,   64,   191,  192,  193, 336,
                                   1007, 1008, 1009, 2016, 2017};
  for (size_t li = 0; li < sizeof(malloc_lengths) / sizeof(malloc_lengths[0]);
       ++li) {
    const size_t len = malloc_lengths[li];
    for (size_t offset = 0; offset < 64; ++offset) {
      const size_t alloc_len = (offset + len == 0) ? 1 : (offset + len);
      std::unique_ptr<char, FreeDeleter> raw(
          static_cast<char*>(std::malloc(alloc_len)));
      ASSERT_NE(nullptr, raw.get());
      for (size_t a = 0; a < offset; ++a) {
        raw.get()[a] = static_cast<char>(0xa5);
      }
      for (size_t i = 0; i < len; ++i) {
        raw.get()[offset + i] =
            static_cast<char>(((i * 131) + offset + 17) & 0xff);
      }
      const char* base = raw.get() + offset;
      for (size_t si = 0; si < sizeof(seeds) / sizeof(seeds[0]); ++si) {
        ASSERT_NO_FATAL_FAILURE(
            VerifyAllExtendPaths("malloc", seeds[si], base, len, offset));
      }
    }
  }

#if defined(__unix__) || defined(__APPLE__)
  // Part B: Trailing PROT_NONE guard page via mmap/mprotect.
  const long raw_page_size = sysconf(_SC_PAGESIZE);
  ASSERT_GT(raw_page_size, 0L);
  const size_t page_size = static_cast<size_t>(raw_page_size);
  void* mapped = mmap(nullptr, 2 * page_size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON, -1, 0);
  ASSERT_NE(MAP_FAILED, mapped);
  struct MmapGuard {
    void* ptr;
    size_t size;
    ~MmapGuard() {
      if (ptr != nullptr && ptr != MAP_FAILED) {
        munmap(ptr, size);
      }
    }
  } guard{mapped, 2 * page_size};

  char* region = static_cast<char*>(mapped);
  ASSERT_EQ(0, mprotect(region + page_size, page_size, PROT_NONE));
  for (size_t i = 0; i < page_size; ++i) {
    region[i] = static_cast<char>(((i * 131) + 17) & 0xff);
  }

  const size_t guard_lengths[] = {
      0,  1,  2,   3,   4,   5,   6,   7,   8,    15,   16,   31,   32,   63,
      64, 65, 191, 192, 193, 335, 336, 337, 1007, 1008, 1009, 2015, 2016, 2017};
  for (size_t li = 0; li < sizeof(guard_lengths) / sizeof(guard_lengths[0]);
       ++li) {
    const size_t len = guard_lengths[li];
    if (len > page_size) {
      continue;
    }
    const char* buf = region + page_size - len;
    const size_t offset = (page_size - len) & 63U;
    for (size_t si = 0; si < sizeof(seeds) / sizeof(seeds[0]); ++si) {
      ASSERT_NO_FATAL_FAILURE(
          VerifyAllExtendPaths("guard_page", seeds[si], buf, len, offset));
    }
  }

  guard.ptr = nullptr;
  ASSERT_EQ(0, munmap(mapped, 2 * page_size));
#endif
}

TEST_F(CRC, Benchmark) {
  const size_t sizes[] = {64, 256, 1024, 4096, 65536};
  std::vector<char> buf(65536, 0x5a);
  for (size_t i = 0; i < buf.size(); ++i) {
    buf[i] = static_cast<char>((i * 73 + 19) & 0xff);
  }
  for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
    const size_t len = sizes[s];
    const size_t total_bytes = 64ULL * 1024 * 1024;
    const size_t iters = total_bytes / len;
    uint32_t crc = 0;
    butil::Timer timer;
    timer.start();
    for (size_t i = 0; i < iters; ++i) {
      crc = Extend(crc, buf.data(), len);
    }
    timer.stop();
    const double elapsed_s = static_cast<double>(timer.n_elapsed()) / 1e9;
    const double mb_per_s =
        elapsed_s > 0.0
            ? (static_cast<double>(iters * len) / (1024.0 * 1024.0)) / elapsed_s
            : 0.0;
    std::cout << "CRC32C size=" << len << "B throughput=" << mb_per_s
              << " MiB/s (crc=" << crc << ")" << std::endl;
  }
}

}  // namespace crc32c
}  // namespace butil
