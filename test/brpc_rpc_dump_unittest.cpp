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

#include <memory>
#include <gtest/gtest.h>
#include "brpc/rpc_dump.h"
#include "butil/file_util.h"
#include "butil/files/scoped_temp_dir.h"

TEST(RpcDumpTest, reads_protocol_ids_from_1_17) {
    // Each record has a two-byte RpcDumpMeta containing only field 5.
    const char dump[] =
        "PRPC\0\0\0\2\0\0\0\2\x28\x01"
        "PRPC\0\0\0\2\0\0\0\2\x28\x03"
        "PRPC\0\0\0\2\0\0\0\2\x28\x04"
        "PRPC\0\0\0\2\0\0\0\2\x28\x07"
        "PRPC\0\0\0\2\0\0\0\2\x28\x0c";
    butil::ScopedTempDir dir;
    ASSERT_TRUE(dir.CreateUniqueTempDir());
    const int size = sizeof(dump) - 1;
    ASSERT_EQ(size, butil::WriteFile(dir.path().Append("requests"), dump, size));

    brpc::SampleIterator it(dir.path().value());
    for (brpc::ProtocolType expected : {brpc::PROTOCOL_BAIDU_STD, brpc::PROTOCOL_HULU_PBRPC,
                                        brpc::PROTOCOL_SOFA_PBRPC, brpc::PROTOCOL_HTTP,
                                        brpc::PROTOCOL_NSHEAD}) {
        std::unique_ptr<brpc::SampledRequest> sample(it.Next());
        ASSERT_TRUE(sample);
        EXPECT_EQ(expected, sample->meta.protocol_type());
    }
}
