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


#ifdef BRPC_WITH_GDR
#include <cuda.h>
#include <cuda_runtime.h>
#include <memory>
#endif

#include <gflags/gflags.h>
#include "butil/atomicops.h"
#include "butil/logging.h"
#include "butil/time.h"
#include "brpc/server.h"
#include "bvar/variable.h"
#include "test.pb.h"

#ifdef BRPC_WITH_RDMA

DEFINE_int32(port, 8002, "TCP Port of this server");
DEFINE_bool(use_rdma, true, "Use RDMA or not");
DEFINE_bool(use_gdr, false, "Use GDR or not");
#ifdef BRPC_WITH_GDR
DEFINE_bool(consume_on_gpu, false,
            "Demonstrate how the app consumes the received device attachment"
            " when GDR is enabled: copy ALL received bytes (host attachment"
            " first, then the device attachment) into ONE contiguous"
            " app-owned GPU buffer (D2D) and use them on the GPU (only"
            " meaningful with --use_gdr)");
#endif

butil::atomic<uint64_t> g_last_time(0);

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
#ifdef BRPC_WITH_GDR
            if (!cntl->request_device_attachment().empty()) {
                // GDR path: the received device attachment is a borrowed
                // view over brpc's GDR pool blocks (valid until done_guard
                // runs). With GDR enabled on the server, ALL attachment
                // bytes land here: the host attachment first (if any), then
                // the device attachment. --consume_on_gpu demonstrates how
                // the app consumes them: copy the WHOLE device attachment
                // into ONE contiguous app-owned GPU buffer (D2D gather of
                // the non-contiguous blocks) and use them on the GPU (e.g.
                // feed a CUDA kernel); a receiver that needs the host part
                // on CPU copies the needed prefix back itself
                // (GpuBuf::copy_from_gpu with to_gpu=false).
                if (FLAGS_consume_on_gpu) {
                    const butil::GpuBuf& att =
                            cntl->request_device_attachment();
                    const size_t size = att.size();
                    if (size > 0) {
                        void* gpu_addr = nullptr;
                        if (cudaMalloc(&gpu_addr, size) != cudaSuccess) {
                            cntl->SetFailed(ENOMEM,
                                            "Fail to alloc gpu memory for attachment");
                            return;
                        }
                        if (att.copy_from_gpu(gpu_addr, size, 0,
                                              /*to_gpu=*/true) != size) {
                            cudaFree(gpu_addr);
                            cntl->SetFailed(EIO,
                                            "Fail to copy attachment to gpu memory");
                            return;
                        }
                        // gpu_addr now holds ALL attachment bytes in one
                        // contiguous app-owned GPU buffer; the app consumes
                        // it directly (e.g. feeds a CUDA kernel) and
                        // releases it when done.
                        cudaFree(gpu_addr);
                    }
                }
                if (request->echo_attachment()) {
                    // Echo the device bytes back as the response's device
                    // attachment. The blocks are borrowed from brpc's GDR
                    // pool: sending moves them into the endpoint's in-flight
                    // GpuBuf, which keeps them alive until send completion.
                    // (Cannot be combined with --consume_on_gpu: the
                    // borrowed view is single-use.)
                    cntl->response_device_attachment() =
                            cntl->request_device_attachment();
                }
            } else
#endif
            if (request->echo_attachment())
            {
                cntl->response_attachment().append(cntl->request_attachment());
            }
        }
    }
};
}

int main(int argc, char* argv[]) {
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);

    if (FLAGS_use_gdr && !FLAGS_use_rdma) {
        LOG(ERROR) << "--use_gdr requires --use_rdma to be enabled";
        return -1;
    }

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
#ifdef BRPC_WITH_GDR
    if (FLAGS_use_gdr) {
        options.socket_mode = brpc::SOCKET_MODE_GDR;
    }
#endif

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
