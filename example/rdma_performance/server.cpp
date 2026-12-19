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


#include <errno.h>
#include <gflags/gflags.h>
#include "butil/atomicops.h"
#include "butil/logging.h"
#include "butil/time.h"
#include "brpc/rdma/memory_allocator.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/server.h"
#include "bvar/variable.h"
#include "test.pb.h"

#ifdef BRPC_WITH_RDMA

DEFINE_int32(port, 8002, "TCP Port of this server");
DEFINE_bool(use_rdma, true, "Use RDMA or not");
DEFINE_uint32(read_block_size, 0, "Echo source block size in bytes with --rdma_enable_read. "
              "Zero always shares the request blocks");

butil::atomic<uint64_t> g_last_time(0);

// Reuse readable request blocks when rebuilding would not reduce their count.
// The transport still decides whether to publish the response for READ.
static bool CanShareEcho(const butil::IOBuf& input) {
    if (!FLAGS_use_rdma || !brpc::rdma::FLAGS_rdma_enable_read ||
        FLAGS_read_block_size == 0 || input.empty() ||
        input.size() < brpc::rdma::FLAGS_rdma_read_min_size) {
        return true;
    }
    if (input.backing_block_num() > 1 + (input.size() - 1) / FLAGS_read_block_size) {
        return false;
    }
    for (size_t i = 0; i < input.backing_block_num(); ++i) {
        butil::StringPiece bytes;
        uint32_t rkey;
        if (!brpc::rdma::GetBackingBlockRKey(input, i, &bytes, &rkey)) {
            return false;
        }
    }
    return true;
}

namespace test {
class PerfTestServiceImpl : public PerfTestService {
public:
    PerfTestServiceImpl() {}
    ~PerfTestServiceImpl() {}

    void Test(google::protobuf::RpcController* cntl_base,
              const PerfTestRequest* request,
              PerfTestResponse* response,
              google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        uint64_t last = g_last_time.load(butil::memory_order_relaxed);
        uint64_t now = butil::monotonic_time_us();
        if (now > last && now - last > 100000) {
            if (g_last_time.exchange(now, butil::memory_order_relaxed) == last) {
                response->set_cpu_usage(bvar::Variable::describe_exposed("process_cpu_usage"));
            } else {
                response->set_cpu_usage("");
            }
        } else {
            response->set_cpu_usage("");
        }
        if (request->echo_attachment()) {
            brpc::Controller* cntl =
                static_cast<brpc::Controller*>(cntl_base);
            const butil::IOBuf& input = cntl->request_attachment();
            if (CanShareEcho(input)) {
                cntl->response_attachment().append(input);
                return;
            }
            auto out = brpc::rdma::MakeReadSourceAppender(FLAGS_read_block_size);
            for (size_t i = 0; i < input.backing_block_num(); ++i) {
                if (out.append(input.backing_block(i)) != 0) {
                    cntl->SetFailed(ENOMEM, "Failed to build echo attachment");
                    return;
                }
            }
            out.move_to(cntl->response_attachment());
        }
    }
};
}

int main(int argc, char* argv[]) {
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);

    brpc::Server server;
    test::PerfTestServiceImpl perf_test_service_impl;

    if (server.AddService(&perf_test_service_impl, 
                          brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
        LOG(ERROR) << "Fail to add service";
        return -1;
    }
    g_last_time.store(0, butil::memory_order_relaxed);

    brpc::ServerOptions options;
    options.socket_mode = FLAGS_use_rdma? brpc::SOCKET_MODE_RDMA : brpc::SOCKET_MODE_TCP;
    if (server.Start(FLAGS_port, &options) != 0) {
        LOG(ERROR) << "Fail to start EchoServer";
        return -1;
    }

    server.RunUntilAskedToQuit();
    return 0;
}

#else


int main(int argc, char* argv[]) {
    LOG(ERROR) << " brpc is not compiled with rdma. To enable it, please refer to https://github.com/apache/brpc/blob/master/docs/en/rdma.md";
    return 0;
}

#endif
