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

#ifndef BRPC_TEST_RDMA_TEST_FLAGS_H
#define BRPC_TEST_RDMA_TEST_FLAGS_H

#include <string.h>
#include <vector>
#include <gflags/gflags.h>

DECLARE_bool(rdma_test_enable);

namespace brpc {
namespace rdma_test {

inline void ParseRdmaTestFlags(int argc, char** argv) {
    // Parse gflags on non-gtest arguments first because Abseil-backed GoogleTest
    // strips unrecognized --flag=value options inside InitGoogleTest().
    std::vector<char*> gflags_args{argv[0]};
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "--gtest_", 8) != 0 && strcmp(argv[i], "--") != 0) {
            gflags_args.push_back(argv[i]);
        }
    }
    int gflags_argc = static_cast<int>(gflags_args.size());
    gflags_args.push_back(nullptr);
    char** gflags_argv = gflags_args.data();
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&gflags_argc, &gflags_argv, true);
}

}  // namespace rdma_test
}  // namespace brpc

#endif  // BRPC_TEST_RDMA_TEST_FLAGS_H
