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

// Date: 2017/04/25 00:23:12

#include <gtest/gtest.h>
#include <pthread.h>
#include "brpc/details/hpack.h"
#include "butil/logging.h"

class HPackTest : public testing::Test {
};

static void* DecodeManyDynamicTableSizeUpdates(void*) {
    brpc::HPacker p;
    if (p.Init(4096) != 0) {
        return (void*)1;
    }

    butil::IOBuf buf;
    std::string updates(200000, '\x20');
    buf.append(updates);

    brpc::HPacker::Header h;
    return (void*)(p.Decode(&buf, &h) != 0);
}

TEST_F(HPackTest, many_dynamic_table_size_updates) {
    // Decode many consecutive Dynamic Table Size Update entries on a low-stack
    // thread so that excessive stack usage (e.g. recursion over the updates)
    // would be caught. Avoid fork(): brpc spawns background threads (such as
    // bvar_sampler), so a fork() in this multithreaded process inherits
    // mutexes locked by the forked-away thread, which are never released in
    // the child and deadlock it (the parent then blocks in waitpid forever).
    pthread_attr_t attr;
    ASSERT_EQ(0, pthread_attr_init(&attr));
    ASSERT_EQ(0, pthread_attr_setstacksize(&attr, 64 * 1024));
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, &attr, DecodeManyDynamicTableSizeUpdates, nullptr));
    pthread_attr_destroy(&attr);
    void* ret = nullptr;
    ASSERT_EQ(0, pthread_join(tid, &ret));
    ASSERT_EQ(nullptr, ret);
}

TEST_F(HPackTest, dynamic_table_size_update_before_header) {
    brpc::HPacker p;
    ASSERT_EQ(0, p.Init(4096));

    butil::IOBuf buf;
    uint8_t encoded[] = {
        0x20,  // Dynamic table size update to 0.
        0x82,  // Indexed :method: GET.
    };
    buf.append(encoded, sizeof(encoded));

    brpc::HPacker::Header h;
    ASSERT_EQ((ssize_t)sizeof(encoded), p.Decode(&buf, &h));
    ASSERT_TRUE(buf.empty());
    ASSERT_EQ(":method", h.name);
    ASSERT_EQ("GET", h.value);
}

TEST_F(HPackTest, dynamic_table_size_update_over_advertised_limit) {
    // RFC 7541 section 4.2/6.3: a dynamic table size update must not exceed
    // the max size this decoder advertised via SETTINGS_HEADER_TABLE_SIZE
    // (i.e. what Init() was called with), not the protocol default of 4096.
    // Previously the update was validated against the compile-time default,
    // so a decoder initialized with a smaller table accepted a peer update
    // that regrew the table beyond the queue it was sized for.
    brpc::HPacker p;
    ASSERT_EQ(0, p.Init(256));
    {
        // Update to 256 (== advertised limit) is acceptable.
        butil::IOBuf buf;
        uint8_t ok[] = { 0x3F, 0xE1, 0x01 };  // size update to 256
        buf.append(ok, sizeof(ok));
        brpc::HPacker::Header h;
        ASSERT_GE(p.Decode(&buf, &h), 0);
    }
    {
        // Update to 4096 (> advertised 256) must be rejected as malformed,
        // even though it equals the protocol default.
        butil::IOBuf buf;
        uint8_t bad[] = { 0x3F, 0xE1, 0x1F };  // size update to 4096
        buf.append(bad, sizeof(bad));
        brpc::HPacker::Header h;
        ASSERT_EQ(-1, p.Decode(&buf, &h));
    }
}

TEST_F(HPackTest, integer_with_overlong_continuation) {
    brpc::HPacker p;
    ASSERT_EQ(0, p.Init(4096));

    // Indexed header field whose index is encoded with a 7-bit prefix of all
    // ones (0xFF) followed by a long run of 0x80 continuation octets. Each
    // 0x80 carries a zero payload, so the decoded value never grows past its
    // MAX_HPACK_INTEGER guard, but the per-octet shift amount does. Decode must
    // reject this as malformed instead of shifting by 64+ bits.
    butil::IOBuf buf;
    uint8_t encoded[1 + 20];
    encoded[0] = 0xFF;
    for (size_t i = 1; i < sizeof(encoded); ++i) {
        encoded[i] = 0x80;
    }
    buf.append(encoded, sizeof(encoded));

    brpc::HPacker::Header h;
    ASSERT_LT(p.Decode(&buf, &h), 0);
}

// Copied test cases from example of rfc7541
TEST_F(HPackTest, header_with_indexing) {
    brpc::HPacker p1;
    ASSERT_EQ(0, p1.Init(4096));
    brpc::HPacker p2;
    ASSERT_EQ(0, p2.Init(4096));
    brpc::HPacker::Header h;
    h.name = "Custom-Key";
    h.value = "custom-header";
    brpc::HPackOptions options;
    options.index_policy = brpc::HPACK_INDEX_HEADER;
    butil::IOBufAppender buf;
    p1.Encode(&buf, h, options);
    const ssize_t nwrite = buf.buf().size();
    LOG(INFO) << butil::ToPrintable(buf.buf());
    uint8_t expected[] = {
        0x40, 0x0a, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x6b, 0x65, 0x79,
        0x0d, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x68, 0x65, 0x61, 0x64,
        0x65, 0x72};
    butil::StringPiece sp((char*)expected, sizeof(expected));
    ASSERT_TRUE(buf.buf().equals(sp));
    brpc::HPacker::Header h2;
    ssize_t nread = p2.Decode(&buf.buf(), &h2);
    ASSERT_EQ(nread, nwrite);
    ASSERT_TRUE(buf.buf().empty());
    std::string lowercase_name = h.name;
    brpc::tolower(&lowercase_name);
    ASSERT_EQ(lowercase_name, h2.name);
    ASSERT_EQ(h.value, h2.value);
}

TEST_F(HPackTest, header_without_indexing) {
    brpc::HPacker p1;
    ASSERT_EQ(0, p1.Init(4096));
    brpc::HPacker p2;
    ASSERT_EQ(0, p2.Init(4096));
    brpc::HPacker::Header h;
    h.name = ":path";
    h.value = "/sample/path";
    brpc::HPackOptions options;
    options.index_policy = brpc::HPACK_NOT_INDEX_HEADER;
    butil::IOBufAppender buf;
    p1.Encode(&buf, h, options);
    const ssize_t nwrite = buf.buf().size();
    LOG(INFO) << butil::ToPrintable(buf.buf());
    uint8_t expected[] = {
        0x04, 0x0c, 0x2f, 0x73, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2f, 0x70, 0x61,
        0x74, 0x68, 
    };
    butil::StringPiece sp((char*)expected, sizeof(expected));
    ASSERT_TRUE(buf.buf().equals(sp));
    brpc::HPacker::Header h2;
    ssize_t nread = p2.Decode(&buf.buf(), &h2);
    ASSERT_EQ(nread, nwrite);
    ASSERT_TRUE(buf.buf().empty());
    std::string lowercase_name = h.name;
    brpc::tolower(&lowercase_name);
    ASSERT_EQ(lowercase_name, h2.name);
    ASSERT_EQ(h.value, h2.value);
}

TEST_F(HPackTest, header_never_indexed) {
    brpc::HPacker p1;
    ASSERT_EQ(0, p1.Init(4096));
    brpc::HPacker p2;
    ASSERT_EQ(0, p2.Init(4096));
    brpc::HPacker::Header h;
    h.name = "password";
    h.value = "secret";
    brpc::HPackOptions options;
    options.index_policy = brpc::HPACK_NEVER_INDEX_HEADER;
    butil::IOBufAppender buf;
    p1.Encode(&buf, h, options);
    const ssize_t nwrite = buf.buf().size();
    LOG(INFO) << butil::ToPrintable(buf.buf());
    uint8_t expected[] = {
        0x10, 0x08, 0x70, 0x61, 0x73, 0x73, 0x77, 0x6f, 0x72, 0x64,
        0x06, 0x73, 0x65, 0x63, 0x72, 0x65, 0x74, 
    };
    butil::StringPiece sp((char*)expected, sizeof(expected));
    ASSERT_TRUE(buf.buf().equals(sp));
    brpc::HPacker::Header h2;
    ssize_t nread = p2.Decode(&buf.buf(), &h2);
    ASSERT_EQ(nread, nwrite);
    ASSERT_TRUE(buf.buf().empty());
    ASSERT_EQ(h.name, h2.name);
    ASSERT_EQ(h.value, h2.value);
}

TEST_F(HPackTest, indexed_header) {
    brpc::HPacker p1;
    ASSERT_EQ(0, p1.Init(4096));
    brpc::HPacker p2;
    ASSERT_EQ(0, p2.Init(4096));
    brpc::HPacker::Header h;
    h.name = ":method";
    h.value = "GET";
    brpc::HPackOptions options;
    options.index_policy = brpc::HPACK_INDEX_HEADER;
    butil::IOBufAppender buf;
    p1.Encode(&buf, h, options);
    const ssize_t nwrite = buf.buf().size();
    LOG(INFO) << butil::ToPrintable(buf.buf());
    uint8_t expected[] = {
        0x82,
    };
    butil::StringPiece sp((char*)expected, sizeof(expected));
    ASSERT_TRUE(buf.buf().equals(sp));
    brpc::HPacker::Header h2;
    ssize_t nread = p2.Decode(&buf.buf(), &h2);
    ASSERT_EQ(nread, nwrite);
    ASSERT_TRUE(buf.buf().empty());
    ASSERT_EQ(h.name, h2.name);
    ASSERT_EQ(h.value, h2.value);
}

struct ConstHeader {
    const char* name;
    const char* value;
};

TEST_F(HPackTest, requests_without_huffman) {
    brpc::HPacker p1;
    ASSERT_EQ(0, p1.Init(4096));
    brpc::HPacker p2;
    ASSERT_EQ(0, p2.Init(4096));

    ConstHeader header1[] = { 
        {":method", "GET"},
        {":scheme", "http"},
        {":path", "/"},
        {":authority", "www.example.com"},
    };
    butil::IOBufAppender buf;
    for (size_t i = 0; i < ARRAY_SIZE(header1); ++i) {
        brpc::HPacker::Header h;
        h.name = header1[i].name;
        h.value = header1[i].value;
        brpc::HPackOptions options;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected1[] = {
        0x82, 0x86, 0x84, 0x41, 0x0f, 0x77, 0x77, 0x77, 0x2e, 0x65, 0x78,
        0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x63, 0x6f, 0x6d, 
    };
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected1, sizeof(expected1))));
    for (size_t i = 0; i < ARRAY_SIZE(header1); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header1[i].name, h.name);
        ASSERT_EQ(header1[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());

    ConstHeader header2[] = { 
        {":method", "GET"},
        {":scheme", "http"},
        {":path", "/"},
        {":authority", "www.example.com"},
        {"cache-control", "no-cache"},
    };

    for (size_t i = 0; i < ARRAY_SIZE(header2); ++i) {
        brpc::HPacker::Header h;
        h.name = header2[i].name;
        h.value = header2[i].value;
        brpc::HPackOptions options;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected2[] = {
        0x82, 0x86, 0x84, 0xbe, 0x58, 0x08, 0x6e, 0x6f, 0x2d,
        0x63, 0x61, 0x63, 0x68, 0x65, 
    };
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected2, sizeof(expected2))));
    for (size_t i = 0; i < ARRAY_SIZE(header2); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header2[i].name, h.name);
        ASSERT_EQ(header2[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());
    ConstHeader header3[] = { 
        {":method", "GET"},
        {":scheme", "https"},
        {":path", "/index.html"},
        {":authority", "www.example.com"},
        {"custom-key", "custom-value"},
    };

    for (size_t i = 0; i < ARRAY_SIZE(header3); ++i) {
        brpc::HPacker::Header h;
        h.name = header3[i].name;
        h.value = header3[i].value;
        brpc::HPackOptions options;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected3[] = {
        0x82, 0x87, 0x85, 0xbf, 0x40, 0x0a, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d,
        0x2d, 0x6b, 0x65, 0x79, 0x0c, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d,
        0x76, 0x61, 0x6c, 0x75, 0x65, 
    };
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected3, sizeof(expected3))));
    for (size_t i = 0; i < ARRAY_SIZE(header3); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header3[i].name, h.name);
        ASSERT_EQ(header3[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());
}

TEST_F(HPackTest, requests_with_huffman) {
    brpc::HPacker p1;
    ASSERT_EQ(0, p1.Init(4096));
    brpc::HPacker p2;
    ASSERT_EQ(0, p2.Init(4096));

    ConstHeader header1[] = { 
        {":method", "GET"},
        {":scheme", "http"},
        {":path", "/"},
        {":authority", "www.example.com"},
    };
    butil::IOBufAppender buf;
    for (size_t i = 0; i < ARRAY_SIZE(header1); ++i) {
        brpc::HPacker::Header h;
        h.name = header1[i].name;
        h.value = header1[i].value;
        brpc::HPackOptions options;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        options.encode_name = true;
        options.encode_value = true;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected1[] = {
        0x82, 0x86, 0x84, 0x41, 0x8c, 0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b,
        0xa0, 0xab, 0x90, 0xf4, 0xff
    };
    LOG(INFO) << butil::ToPrintable(buf.buf());
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected1, sizeof(expected1))));
    for (size_t i = 0; i < ARRAY_SIZE(header1); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header1[i].name, h.name);
        ASSERT_EQ(header1[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());

    ConstHeader header2[] = { 
        {":method", "GET"},
        {":scheme", "http"},
        {":path", "/"},
        {":authority", "www.example.com"},
        {"cache-control", "no-cache"},
    };

    for (size_t i = 0; i < ARRAY_SIZE(header2); ++i) {
        brpc::HPacker::Header h;
        h.name = header2[i].name;
        h.value = header2[i].value;
        brpc::HPackOptions options;
        options.encode_name = true;
        options.encode_value = true;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected2[] = {
        0x82, 0x86, 0x84, 0xbe, 0x58, 0x86, 0xa8, 0xeb, 0x10, 0x64, 0x9c, 0xbf, 
    };
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected2, sizeof(expected2))));
    for (size_t i = 0; i < ARRAY_SIZE(header2); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header2[i].name, h.name);
        ASSERT_EQ(header2[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());
    ConstHeader header3[] = { 
        {":method", "GET"},
        {":scheme", "https"},
        {":path", "/index.html"},
        {":authority", "www.example.com"},
        {"custom-key", "custom-value"},
    };

    for (size_t i = 0; i < ARRAY_SIZE(header3); ++i) {
        brpc::HPacker::Header h;
        h.name = header3[i].name;
        h.value = header3[i].value;
        brpc::HPackOptions options;
        options.encode_name = true;
        options.encode_value = true;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected3[] = {
        0x82, 0x87, 0x85, 0xbf, 0x40, 0x88, 0x25, 0xa8, 0x49, 0xe9, 0x5b, 0xa9,
        0x7d, 0x7f, 0x89, 0x25, 0xa8, 0x49, 0xe9, 0x5b, 0xb8, 0xe8, 0xb4, 0xbf, 
    };
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected3, sizeof(expected3))));
    for (size_t i = 0; i < ARRAY_SIZE(header3); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header3[i].name, h.name);
        ASSERT_EQ(header3[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());
}

TEST_F(HPackTest, responses_without_huffman) {
    // https://tools.ietf.org/html/rfc7541#appendix-C.5
    brpc::HPacker p1;
    ASSERT_EQ(0, p1.Init(256));
    brpc::HPacker p2;
    ASSERT_EQ(0, p2.Init(256));

    ConstHeader header1[] = { 
        {":status", "302"},
        {"cache-control", "private"},
        {"date", "Mon, 21 Oct 2013 20:13:21 GMT"},
        {"location", "https://www.example.com"},
    };
    butil::IOBufAppender buf;
    for (size_t i = 0; i < ARRAY_SIZE(header1); ++i) {
        brpc::HPacker::Header h;
        h.name = header1[i].name;
        h.value = header1[i].value;
        brpc::HPackOptions options;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected1[] = {
        0x48, 0x03, 0x33, 0x30, 0x32, 0x58, 0x07, 0x70, 0x72, 0x69, 0x76, 0x61,
        0x74, 0x65, 0x61, 0x1d, 0x4d, 0x6f, 0x6e, 0x2c, 0x20, 0x32, 0x31, 0x20,
        0x4f, 0x63, 0x74, 0x20, 0x32, 0x30, 0x31, 0x33, 0x20, 0x32, 0x30, 0x3a,
        0x31, 0x33, 0x3a, 0x32, 0x31, 0x20, 0x47, 0x4d, 0x54, 0x6e, 0x17, 0x68, 
        0x74, 0x74, 0x70, 0x73, 0x3a, 0x2f, 0x2f, 0x77, 0x77, 0x77, 0x2e, 0x65,
        0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x63, 0x6f, 0x6d, 
    };
    LOG(INFO) << butil::ToPrintable(buf.buf());
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected1, sizeof(expected1))));
    for (size_t i = 0; i < ARRAY_SIZE(header1); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header1[i].name, h.name);
        ASSERT_EQ(header1[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());

    ConstHeader header2[] = { 
        {":status", "307"},
        {"cache-control", "private"},
        {"date", "Mon, 21 Oct 2013 20:13:21 GMT"},
        {"location", "https://www.example.com"},
    };

    for (size_t i = 0; i < ARRAY_SIZE(header2); ++i) {
        brpc::HPacker::Header h;
        h.name = header2[i].name;
        h.value = header2[i].value;
        brpc::HPackOptions options;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected2[] = {
        0x48, 0x03, 0x33, 0x30, 0x37, 0xc1, 0xc0, 0xbf, 
    };
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected2, sizeof(expected2))));
    for (size_t i = 0; i < ARRAY_SIZE(header2); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header2[i].name, h.name);
        ASSERT_EQ(header2[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());
    ConstHeader header3[] = { 
        {":status", "200"},
        {"cache-control", "private"},
        {"date", "Mon, 21 Oct 2013 20:13:22 GMT"},
        {"location", "https://www.example.com"},
        {"content-encoding", "gzip"},
        {"set-cookie", "foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; version=1"},
    };

    for (size_t i = 0; i < ARRAY_SIZE(header3); ++i) {
        brpc::HPacker::Header h;
        h.name = header3[i].name;
        h.value = header3[i].value;
        brpc::HPackOptions options;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected3[] = {
        0x88, 0xc1, 0x61, 0x1d, 0x4d, 0x6f, 0x6e, 0x2c, 0x20, 0x32, 0x31, 0x20,
        0x4f, 0x63, 0x74, 0x20, 0x32, 0x30, 0x31, 0x33, 0x20, 0x32, 0x30, 0x3a,
        0x31, 0x33, 0x3a, 0x32, 0x32, 0x20, 0x47, 0x4d, 0x54, 0xc0, 0x5a, 0x04,
        0x67, 0x7a, 0x69, 0x70, 0x77, 0x38, 0x66, 0x6f, 0x6f, 0x3d, 0x41, 0x53, 
        0x44, 0x4a, 0x4b, 0x48, 0x51, 0x4b, 0x42, 0x5a, 0x58, 0x4f, 0x51, 0x57,
        0x45, 0x4f, 0x50, 0x49, 0x55, 0x41, 0x58, 0x51, 0x57, 0x45, 0x4f, 0x49,
        0x55, 0x3b, 0x20, 0x6d, 0x61, 0x78, 0x2d, 0x61, 0x67, 0x65, 0x3d, 0x33,
        0x36, 0x30, 0x30, 0x3b, 0x20, 0x76, 0x65, 0x72, 0x73, 0x69, 0x6f, 0x6e, 
        0x3d, 0x31, 
    };
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected3, sizeof(expected3))));
    for (size_t i = 0; i < ARRAY_SIZE(header3); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header3[i].name, h.name);
        ASSERT_EQ(header3[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());
}

TEST_F(HPackTest, responses_with_huffman) {
    // https://tools.ietf.org/html/rfc7541#appendix-C.5
    brpc::HPacker p1;
    ASSERT_EQ(0, p1.Init(256));
    brpc::HPacker p2;
    ASSERT_EQ(0, p2.Init(256));

    ConstHeader header1[] = { 
        {":status", "302"},
        {"cache-control", "private"},
        {"date", "Mon, 21 Oct 2013 20:13:21 GMT"},
        {"location", "https://www.example.com"},
    };
    butil::IOBufAppender buf;
    for (size_t i = 0; i < ARRAY_SIZE(header1); ++i) {
        brpc::HPacker::Header h;
        h.name = header1[i].name;
        h.value = header1[i].value;
        brpc::HPackOptions options;
        options.encode_name = true;
        options.encode_value = true;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected1[] = {
        0x48, 0x82, 0x64, 0x02, 0x58, 0x85, 0xae, 0xc3, 0x77, 0x1a, 0x4b, 0x61,
        0x96, 0xd0, 0x7a, 0xbe, 0x94, 0x10, 0x54, 0xd4, 0x44, 0xa8, 0x20, 0x05,
        0x95, 0x04, 0x0b, 0x81, 0x66, 0xe0, 0x82, 0xa6, 0x2d, 0x1b, 0xff, 0x6e,
        0x91, 0x9d, 0x29, 0xad, 0x17, 0x18, 0x63, 0xc7, 0x8f, 0x0b, 0x97, 0xc8, 
        0xe9, 0xae, 0x82, 0xae, 0x43, 0xd3,             
    };
    LOG(INFO) << butil::ToPrintable(buf.buf());
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected1, sizeof(expected1))));
    for (size_t i = 0; i < ARRAY_SIZE(header1); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header1[i].name, h.name);
        ASSERT_EQ(header1[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());

    ConstHeader header2[] = { 
        {":status", "307"},
        {"cache-control", "private"},
        {"date", "Mon, 21 Oct 2013 20:13:21 GMT"},
        {"location", "https://www.example.com"},
    };

    for (size_t i = 0; i < ARRAY_SIZE(header2); ++i) {
        brpc::HPacker::Header h;
        h.name = header2[i].name;
        h.value = header2[i].value;
        brpc::HPackOptions options;
        options.encode_name = true;
        options.encode_value = true;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected2[] = {
        0x48, 0x83, 0x64, 0x0e, 0xff, 0xc1, 0xc0, 0xbf, 
    };
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected2, sizeof(expected2))));
    for (size_t i = 0; i < ARRAY_SIZE(header2); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header2[i].name, h.name);
        ASSERT_EQ(header2[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());
    ConstHeader header3[] = { 
        {":status", "200"},
        {"cache-control", "private"},
        {"date", "Mon, 21 Oct 2013 20:13:22 GMT"},
        {"location", "https://www.example.com"},
        {"content-encoding", "gzip"},
        {"set-cookie", "foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; version=1"},
    };

    for (size_t i = 0; i < ARRAY_SIZE(header3); ++i) {
        brpc::HPacker::Header h;
        h.name = header3[i].name;
        h.value = header3[i].value;
        brpc::HPackOptions options;
        options.encode_name = true;
        options.encode_value = true;
        options.index_policy = brpc::HPACK_INDEX_HEADER;
        p1.Encode(&buf, h, options);
    }
    uint8_t expected3[] = {
        0x88, 0xc1, 0x61, 0x96, 0xd0, 0x7a, 0xbe, 0x94, 0x10, 0x54, 0xd4, 0x44,
        0xa8, 0x20, 0x05, 0x95, 0x04, 0x0b, 0x81, 0x66, 0xe0, 0x84, 0xa6, 0x2d,
        0x1b, 0xff, 0xc0, 0x5a, 0x83, 0x9b, 0xd9, 0xab, 0x77, 0xad, 0x94, 0xe7,
        0x82, 0x1d, 0xd7, 0xf2, 0xe6, 0xc7, 0xb3, 0x35, 0xdf, 0xdf, 0xcd, 0x5b, 
        0x39, 0x60, 0xd5, 0xaf, 0x27, 0x08, 0x7f, 0x36, 0x72, 0xc1, 0xab, 0x27,
        0x0f, 0xb5, 0x29, 0x1f, 0x95, 0x87, 0x31, 0x60, 0x65, 0xc0, 0x03, 0xed,
        0x4e, 0xe5, 0xb1, 0x06, 0x3d, 0x50, 0x07,
    };
    ASSERT_TRUE(buf.buf().equals(butil::StringPiece((char*)expected3, sizeof(expected3))));
    for (size_t i = 0; i < ARRAY_SIZE(header3); ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p2.Decode(&buf.buf(), &h), 0);
        ASSERT_EQ(header3[i].name, h.name);
        ASSERT_EQ(header3[i].value, h.value);
    }
    ASSERT_TRUE(buf.buf().empty());
}

TEST_F(HPackTest, many_small_indexed_headers) {
    // Each entry below is a "literal header field with incremental indexing"
    // (0x40) with a 1-byte name ("a") and an empty value, costing
    // name(1) + value(0) + 32 = 33 bytes in the dynamic table (rfc7541 4.1).
    // 121 of them stay under the default 4096-byte table (121*33 = 3993) so
    // none are evicted and all must decode. The decode table's ring buffer was
    // previously sized for 34-byte entries (4096/34 = 120), so the 121st
    // AddHeader() tripped CHECK(!full()) and aborted the process.
    brpc::HPacker p;
    ASSERT_EQ(0, p.Init(4096));

    const int num_headers = 121;
    butil::IOBuf buf;
    for (int i = 0; i < num_headers; ++i) {
        const uint8_t entry[] = {0x40, 0x01, (uint8_t)'a', 0x00};
        buf.append(entry, sizeof(entry));
    }
    for (int i = 0; i < num_headers; ++i) {
        brpc::HPacker::Header h;
        ASSERT_GT(p.Decode(&buf, &h), 0) << "failed at header " << i;
        ASSERT_EQ("a", h.name);
        ASSERT_TRUE(h.value.empty());
    }
    ASSERT_TRUE(buf.empty());
}

TEST_F(HPackTest, zero_size_dynamic_table) {
    // max_size == 0 disables the dynamic table. num_headers then rounds down to
    // 0, and malloc(0) may return NULL, so Init must still keep one slot and
    // succeed. No entry is ever stored because entry_size > max_size.
    brpc::HPacker p;
    ASSERT_EQ(0, p.Init(0));
}

TEST_F(HPackTest, empty_header_name) {
    // RFC 7541 requires a literal header name to be non-empty. A zero-length
    // name consumes one byte on the wire (the 0x00 length octet), so the
    // "name_bytes <= 0" guard in DecodeWithKnownPrefix() did not reject it.
    // The empty name then reached IndexTable::AddHeader(), whose
    // CHECK(!h.name.empty()) aborted the process, so a single small HEADERS
    // frame from an unauthenticated peer could kill an HTTP/2 server.
    const uint8_t literals[][3] = {
        {0x40, 0x00, 0x00},  // with incremental indexing
        {0x00, 0x00, 0x00},  // without indexing
        {0x10, 0x00, 0x00},  // never indexed
        {0x40, 0x80, 0x00},  // with incremental indexing, Huffman-encoded name
    };
    for (size_t i = 0; i < sizeof(literals) / sizeof(literals[0]); ++i) {
        brpc::HPacker p;
        ASSERT_EQ(0, p.Init(4096));
        butil::IOBuf buf;
        buf.append(literals[i], sizeof(literals[i]));
        brpc::HPacker::Header h;
        ASSERT_EQ(-1, p.Decode(&buf, &h)) << "case " << i;
    }
}

TEST_F(HPackTest, incomplete_literal_returns_zero_without_advancing) {
    const uint8_t cases[][6] = {
        {0x40, 0x01, 'x', 0x02, 'a', 'b'},  // incremental indexing
        {0x00, 0x01, 'x', 0x02, 'a', 'b'},  // without indexing
        {0x10, 0x01, 'x', 0x02, 'a', 'b'},  // never indexed
    };
    for (size_t c = 0; c < ARRAY_SIZE(cases); ++c) {
        brpc::HPacker p;
        ASSERT_EQ(0, p.Init(4096));
        for (size_t len = 1; len < 6; ++len) {
            butil::IOBuf buf;
            buf.append(cases[c], len);
            butil::IOBufBytesIterator it(buf);
            brpc::HPacker::Header h;
            ASSERT_EQ(0, p.Decode(it, &h)) << "case " << c << " len " << len;
            ASSERT_EQ(len, it.bytes_left()) << "case " << c << " len " << len;
        }
        butil::IOBuf full;
        full.append(cases[c], 6);
        butil::IOBufBytesIterator it(full);
        brpc::HPacker::Header h;
        ASSERT_EQ(6, p.Decode(it, &h)) << "case " << c;
        ASSERT_EQ(0u, it.bytes_left());
        ASSERT_EQ("x", h.name);
        ASSERT_EQ("ab", h.value);
    }
}

TEST_F(HPackTest, incomplete_multibyte_integer_returns_zero_without_advancing) {
    // Multi-byte name length (>= 127) and value length (>= 127).
    const std::string long_name(260, 'n');
    const std::string long_val(260, 'v');
    const uint8_t prefixes[] = {0x40, 0x00, 0x10};
    for (size_t pi = 0; pi < ARRAY_SIZE(prefixes); ++pi) {
        const std::pair<std::string, std::string> kv_cases[] = {
            {long_name, "ok"},
            {"x", long_val},
        };
        for (size_t ki = 0; ki < ARRAY_SIZE(kv_cases); ++ki) {
            brpc::HPacker p;
            ASSERT_EQ(0, p.Init(4096));
            butil::IOBuf encoded;
            encoded.push_back(prefixes[pi]);
            auto append_str = [&](const std::string& s) {
                if (s.size() < 127) {
                    encoded.push_back(static_cast<uint8_t>(s.size()));
                } else {
                    encoded.push_back(0x7f);
                    size_t rem = s.size() - 127;
                    while (rem >= 128) {
                        encoded.push_back(static_cast<uint8_t>((rem & 0x7f) | 0x80));
                        rem >>= 7;
                    }
                    encoded.push_back(static_cast<uint8_t>(rem));
                }
                encoded.append(s);
            };
            append_str(kv_cases[ki].first);
            append_str(kv_cases[ki].second);

            const std::string raw = encoded.to_string();
            for (size_t len = 1; len < raw.size(); ++len) {
                butil::IOBuf part;
                part.append(raw.data(), len);
                butil::IOBufBytesIterator it(part);
                brpc::HPacker::Header h;
                ASSERT_EQ(0, p.Decode(it, &h))
                    << "prefix=" << pi << " kv=" << ki << " len=" << len;
                ASSERT_EQ(len, it.bytes_left())
                    << "prefix=" << pi << " kv=" << ki << " len=" << len;
            }
            butil::IOBuf full;
            full.append(raw);
            butil::IOBufBytesIterator it(full);
            brpc::HPacker::Header h;
            ASSERT_EQ(static_cast<ssize_t>(raw.size()), p.Decode(it, &h));
            ASSERT_EQ(0u, it.bytes_left());
            ASSERT_EQ(kv_cases[ki].first, h.name);
            ASSERT_EQ(kv_cases[ki].second, h.value);
        }
    }

    // Indexed header field with multi-byte index >= 127 (index 256 ->
    // 0xff 0x81 0x01) and literal with indexed name >= 127.
    {
        brpc::HPacker enc;
        ASSERT_EQ(0, enc.Init(16384));
        brpc::HPacker dec;
        ASSERT_EQ(0, dec.Init(16384));
        brpc::HPackOptions opt;
        opt.index_policy = brpc::HPACK_INDEX_HEADER;
        for (int i = 0; i < 200; ++i) {
            butil::IOBufAppender app;
            brpc::HPacker::Header h("k" + std::to_string(i), "v" + std::to_string(i));
            enc.Encode(&app, h, opt);
            brpc::HPacker::Header out;
            ASSERT_GT(dec.Decode(&app.buf(), &out), 0);
        }
        // Newest entry (k199) is at index 62; index 256 is k5 (62 + 194 = 256).
        const uint8_t indexed_256[] = {0xff, 0x81, 0x01};
        for (size_t len = 1; len < sizeof(indexed_256); ++len) {
            butil::IOBuf part;
            part.append(indexed_256, len);
            butil::IOBufBytesIterator it(part);
            brpc::HPacker::Header h;
            ASSERT_EQ(0, dec.Decode(it, &h)) << "len=" << len;
            ASSERT_EQ(len, it.bytes_left()) << "len=" << len;
        }
        {
            butil::IOBuf full;
            full.append(indexed_256, sizeof(indexed_256));
            butil::IOBufBytesIterator it(full);
            brpc::HPacker::Header h;
            ASSERT_EQ(static_cast<ssize_t>(sizeof(indexed_256)), dec.Decode(it, &h));
            ASSERT_EQ(0u, it.bytes_left());
            ASSERT_EQ("k5", h.name);
            ASSERT_EQ("v5", h.value);
        }

        // Literal without indexing, indexed name at index 256 (4-bit prefix
        // 0x0f, 256 - 15 = 241 = 0x71 + 0x01*128 -> 0x0f 0xf1 0x01).
        const uint8_t lit_idx_256[] = {0x0f, 0xf1, 0x01, 0x02, 'o', 'k'};
        for (size_t len = 1; len < sizeof(lit_idx_256); ++len) {
            butil::IOBuf part;
            part.append(lit_idx_256, len);
            butil::IOBufBytesIterator it(part);
            brpc::HPacker::Header h;
            ASSERT_EQ(0, dec.Decode(it, &h)) << "len=" << len;
            ASSERT_EQ(len, it.bytes_left()) << "len=" << len;
        }
        {
            butil::IOBuf full;
            full.append(lit_idx_256, sizeof(lit_idx_256));
            butil::IOBufBytesIterator it(full);
            brpc::HPacker::Header h;
            ASSERT_EQ(static_cast<ssize_t>(sizeof(lit_idx_256)), dec.Decode(it, &h));
            ASSERT_EQ(0u, it.bytes_left());
            ASSERT_EQ("k5", h.name);
            ASSERT_EQ("ok", h.value);
        }
    }

    // Dynamic table size update >= 31 (256 -> 0x3f 0xe1 0x01) followed by
    // indexed :method: GET (0x82).
    {
        brpc::HPacker p;
        ASSERT_EQ(0, p.Init(4096));
        const uint8_t size_update_only[] = {0x3f, 0xe1, 0x01};
        for (size_t len = 1; len < sizeof(size_update_only); ++len) {
            butil::IOBuf part;
            part.append(size_update_only, len);
            butil::IOBufBytesIterator it(part);
            brpc::HPacker::Header h;
            ASSERT_EQ(0, p.Decode(it, &h)) << "len=" << len;
            ASSERT_EQ(len, it.bytes_left()) << "len=" << len;
        }
        const uint8_t size_update_and_hdr[] = {0x3f, 0xe1, 0x01, 0x82};
        butil::IOBuf full;
        full.append(size_update_and_hdr, sizeof(size_update_and_hdr));
        butil::IOBufBytesIterator it(full);
        brpc::HPacker::Header h;
        ASSERT_EQ(static_cast<ssize_t>(sizeof(size_update_and_hdr)),
                  p.Decode(it, &h));
        ASSERT_EQ(0u, it.bytes_left());
        ASSERT_EQ(":method", h.name);
        ASSERT_EQ("GET", h.value);
    }
}
