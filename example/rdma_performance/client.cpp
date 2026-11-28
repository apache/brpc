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
#endif
#include <memory>
#include <stdlib.h>
#include <unistd.h>
#include <vector>
#include <gflags/gflags.h>
#include "butil/atomicops.h"
#include "butil/fast_rand.h"
#include "butil/logging.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/server.h"
#include "brpc/channel.h"
#include "bthread/bthread.h"
#include "bvar/latency_recorder.h"
#include "bvar/variable.h"
#include "test.pb.h"

#ifdef BRPC_WITH_RDMA

DEFINE_int32(thread_num, 0, "How many threads are used");
DEFINE_int32(queue_depth, 1, "How many requests can be pending in the queue");
DEFINE_int32(expected_qps, 0, "The expected QPS");
DEFINE_int32(max_thread_num, 16, "The max number of threads are used");
DEFINE_int32(attachment_size, -1, "Attachment size is used (in Bytes)");
DEFINE_bool(echo_attachment, false, "Select whether attachment should be echo");
DEFINE_bool(checksum, false, "Enable CRC32C checksum (with attachment) on the data");
DEFINE_string(connection_type, "single", "Connection type of the channel");
DEFINE_string(protocol, "baidu_std", "Protocol type.");
DEFINE_string(servers, "0.0.0.0:8002+0.0.0.0:8002", "IP Address of servers");
DEFINE_bool(use_rdma, true, "Use RDMA or not");
DEFINE_bool(use_gdr, false, "Use GDR or not");
#ifdef BRPC_WITH_GDR
DEFINE_bool(consume_on_gpu, false,
            "Demonstrate how the app consumes the received device attachment"
            " when GDR is enabled: copy ALL response attachment bytes (host"
            " attachment first, then the device attachment) into ONE contiguous"
            " app-owned GPU buffer (D2D) and use them on the GPU (only"
            " meaningful with --use_gdr and --echo_attachment)");
#endif
DEFINE_int32(rpc_timeout_ms, 2000, "RPC call timeout");
DEFINE_int32(test_seconds, 20, "Test running time");
DEFINE_int32(test_iterations, 0, "Test iterations");
DEFINE_int32(dummy_port, 8001, "Dummy server port number");

bvar::LatencyRecorder g_latency_recorder("client");
bvar::LatencyRecorder g_server_cpu_recorder("server_cpu");
bvar::LatencyRecorder g_client_cpu_recorder("client_cpu");
butil::atomic<uint64_t> g_last_time(0);
butil::atomic<uint64_t> g_total_bytes;
butil::atomic<uint64_t> g_total_cnt;
std::vector<std::string> g_servers;
int rr_index = 0;
volatile bool g_stop = false;

butil::atomic<int64_t> g_token(10000);

static void* GenerateToken(void* arg) {
    int64_t start_time = butil::monotonic_time_ns();
    int64_t accumulative_token = g_token.load(butil::memory_order_relaxed);
    while (!g_stop) {
        bthread_usleep(100000);
        int64_t now = butil::monotonic_time_ns();
        if (accumulative_token * 1000000000 / (now - start_time) < FLAGS_expected_qps) {
            int64_t delta = FLAGS_expected_qps * (now - start_time) / 1000000000 - accumulative_token;
            g_token.fetch_add(delta, butil::memory_order_relaxed);
            accumulative_token += delta;
        }
    }
    return nullptr;
}

class PerformanceTest {
public:
    PerformanceTest(int attachment_size, bool echo_attachment, int thread_index)
        : _addr(nullptr)
        , _channel(nullptr)
        , _start_time(0)
        , _iterations(0)
        , _stop(false)
        , _thread_index(thread_index)
    {
        if (attachment_size > 0) {
#ifdef BRPC_WITH_GDR
            if (FLAGS_use_gdr) {
                int gpu_id = brpc::rdma::GetGPUIndex();
                cudaSetDevice(gpu_id);
                cudaMalloc(&_addr, attachment_size);
                auto pd = brpc::rdma::GetRdmaPd();
                mr = ibv_reg_mr(pd, _addr, attachment_size,
                        IBV_ACCESS_LOCAL_WRITE |
                        IBV_ACCESS_REMOTE_READ |
                        IBV_ACCESS_REMOTE_WRITE);
                if (!mr) {
                    LOG(FATAL) << "Failed to register MR:" << strerror(errno)
                        << ", addr:" << _addr;
                }
                auto deleter = [](void* data) {};
                // The device range (with its MR lkey as the meta) travels in
                // the request's device attachment, outside any IOBuf.
                _device_attachment.append_user_gpu_data_with_meta(
                        _addr, attachment_size, mr->lkey, deleter);
            }
            else
#endif
            {
                _addr = malloc(attachment_size);
                butil::fast_rand_bytes(_addr, attachment_size);
                _attachment.append(_addr, attachment_size);
            }
        }
        _echo_attachment = echo_attachment;
    }

    ~PerformanceTest() {
        if (_addr) {
#ifdef BRPC_WITH_GDR
            if (FLAGS_use_gdr) {
                ibv_dereg_mr(mr);
                cudaFree(_addr);
            }
            else
#endif
            {
                free(_addr);
            }
        }
        delete _channel;
    }

    inline bool IsStop() { return _stop; }

    int Init() {
        brpc::ChannelOptions options;
        options.socket_mode = FLAGS_use_rdma? brpc::SOCKET_MODE_RDMA : brpc::SOCKET_MODE_TCP;
#ifdef BRPC_WITH_GDR
        if (FLAGS_use_gdr) {
            options.socket_mode = brpc::SOCKET_MODE_GDR;
        }
#endif
        options.protocol = FLAGS_protocol;
        options.connection_type = FLAGS_connection_type;
        options.timeout_ms = FLAGS_rpc_timeout_ms;
        options.max_retry = 0;
        // Channels in the same connection_group share connections. Give every
        // thread its own group so each thread talks over its own socket
        // instead of silently multiplexing all threads onto one connection.
        options.connection_group = "rdma_perf_test_" + std::to_string(_thread_index);
        std::string server = g_servers[(rr_index++) % g_servers.size()];
        _channel = new brpc::Channel();
        if (_channel->Init(server.c_str(), &options) != 0) {
            LOG(ERROR) << "Fail to initialize channel";
            return -1;
        }
        brpc::Controller cntl;
        test::PerfTestResponse response;
        test::PerfTestRequest request;
        request.set_echo_attachment(_echo_attachment);
        request.set_checksum(FLAGS_checksum);
        test::PerfTestService_Stub stub(_channel);
        stub.Test(&cntl, &request, &response, nullptr);
        if (cntl.Failed()) {
            LOG(ERROR) << "RPC call failed: " << cntl.ErrorText();
            return -1;
        }
        return 0;
    }

    struct RespClosure {
        brpc::Controller* cntl;
        test::PerfTestResponse* resp;
        PerformanceTest* test;
    };

    void SendRequest() {
        if (FLAGS_expected_qps > 0) {
            while (g_token.load(butil::memory_order_relaxed) <= 0) {
                bthread_usleep(10);
            }
            g_token.fetch_sub(1, butil::memory_order_relaxed);
        }
        RespClosure* closure = new RespClosure;
        test::PerfTestRequest request;
        closure->resp = new test::PerfTestResponse();
        closure->cntl = new brpc::Controller();
        request.set_echo_attachment(_echo_attachment);
        request.set_checksum(FLAGS_checksum);
        if (FLAGS_checksum) {
            // Ask the server to checksum the request (incl. the host
            // attachment) and let the client verify the response. Note the
            // device attachment is NOT covered by checksum_with_attachment
            // (the CRC is computed on the CPU, which cannot read device
            // memory).
            closure->cntl->set_request_checksum_type(brpc::CHECKSUM_TYPE_CRC32C);
            closure->cntl->set_request_checksum_attachment(true);
            closure->cntl->set_response_checksum_type(brpc::CHECKSUM_TYPE_CRC32C);
            closure->cntl->set_response_checksum_attachment(true);
        }
        closure->cntl->request_attachment().append(_attachment);
#ifdef BRPC_WITH_GDR
        // GDR path: send the caller-registered device range as the device
        // attachment (host attachment stays empty). The blocks are shared
        // (shallow copy) with `_device_attachment' so each request keeps the
        // range alive until its send completion.
        if (FLAGS_use_gdr && !_device_attachment.empty()) {
            closure->cntl->request_device_attachment() = _device_attachment;
        }
#endif
        // Count the request bytes actually sent. The device attachment is
        // moved out of the controller on a successful Write (its GpuBuf is
        // transferred to the endpoint), so it cannot be measured in
        // HandleResponse; count here before the call instead.
        size_t sent_bytes = closure->cntl->request_attachment().size();
#if BRPC_WITH_GDR
        sent_bytes += closure->cntl->request_device_attachment().size();
#endif
        g_total_bytes.fetch_add(sent_bytes, butil::memory_order_relaxed);
        closure->test = this;
        google::protobuf::Closure* done = brpc::NewCallback(&HandleResponse, closure);
        test::PerfTestService_Stub stub(_channel);
        stub.Test(closure->cntl, &request, closure->resp, done);
    }

    static void HandleResponse(RespClosure* closure) {
        std::unique_ptr<brpc::Controller> cntl_guard(closure->cntl);
        std::unique_ptr<test::PerfTestResponse> response_guard(closure->resp);
        if (closure->cntl->Failed()) {
            LOG(ERROR) << "RPC call failed: " << closure->cntl->ErrorText();
            closure->test->_stop = true;
            return;
        }

        g_latency_recorder << closure->cntl->latency_us();
        if (closure->resp->cpu_usage().size() > 0) {
            g_server_cpu_recorder << atof(closure->resp->cpu_usage().c_str()) * 100;
        }
        g_total_cnt.fetch_add(1, butil::memory_order_relaxed);

#ifdef BRPC_WITH_GDR
        // GDR path: with GDR enabled on this end, ALL response attachment bytes
        // land in response_device_attachment() (the host attachment first, then
        // the device attachment) as a borrowed view over brpc's GDR pool blocks,
        // valid until the controller is destroyed. --consume_on_gpu demonstrates
        // how the app consumes it: copy the WHOLE attachment into ONE contiguous
        // app-owned GPU buffer (D2D gather of the non-contiguous blocks) and use
        // it on the GPU (e.g. feed a CUDA kernel); an app that needs the host
        // part on CPU copies the needed prefix back itself
        // (GpuBuf::copy_from_gpu with to_gpu=false). This must run before
        // cntl_guard.reset() below, which releases the borrowed blocks.
        if (FLAGS_consume_on_gpu) {
            const butil::GpuBuf& att = closure->cntl->response_device_attachment();
            const size_t size = att.size();
            if (size > 0) {
                void* gpu_addr = nullptr;
                if (cudaMalloc(&gpu_addr, size) != cudaSuccess) {
                    LOG(ERROR) << "Fail to alloc gpu memory for attachment";
                    closure->test->_stop = true;
                    return;
                }
                if (att.copy_from_gpu(gpu_addr, size, 0,
                                      /*to_gpu=*/true) != size) {
                    cudaFree(gpu_addr);
                    LOG(ERROR) << "Fail to copy attachment to gpu memory";
                    closure->test->_stop = true;
                    return;
                }
                // gpu_addr now holds ALL attachment bytes in one contiguous
                // app-owned GPU buffer; the app consumes it directly (e.g.
                // feeds a CUDA kernel) and releases it when done.
                cudaFree(gpu_addr);
            }
        }
#endif

        cntl_guard.reset(nullptr);
        response_guard.reset(nullptr);

        if (closure->test->_iterations == 0 && FLAGS_test_iterations > 0) {
            closure->test->_stop = true;
            return;
        }
        --closure->test->_iterations;
        uint64_t last = g_last_time.load(butil::memory_order_relaxed);
        uint64_t now = butil::cpuwide_time_us();
        if (now > last && now - last > 100000) {
            if (g_last_time.exchange(now, butil::memory_order_relaxed) == last) {
                g_client_cpu_recorder << 
                    atof(bvar::Variable::describe_exposed("process_cpu_usage").c_str()) * 100;
            }
        }
        if (now - closure->test->_start_time > FLAGS_test_seconds * 1000000u) {
            closure->test->_stop = true;
            return;
        }
        closure->test->SendRequest();
    }

    static void* RunTest(void* arg) {
        PerformanceTest* test = (PerformanceTest*)arg;
        test->_start_time = butil::cpuwide_time_us();
        test->_iterations = FLAGS_test_iterations;
        
        for (int i = 0; i < FLAGS_queue_depth; ++i) {
            test->SendRequest();
        }

        return nullptr;
    }

private:
#ifdef BRPC_WITH_GDR
    ibv_mr* mr;
#endif
    void* _addr;
    brpc::Channel* _channel;
    uint64_t _start_time;
    uint32_t _iterations;
    volatile bool _stop;
    butil::IOBuf _attachment;
#ifdef BRPC_WITH_GDR
    // Device bytes of the GDR path: caller-registered GPU range with its
    // MR lkey, sent as the request's device attachment (outside IOBuf).
    butil::GpuBuf _device_attachment;
#endif
    bool _echo_attachment;
    // Index of the thread owning this instance; used to give every thread its
    // own connection_group so that the channels do not share one socket.
    int _thread_index;
};

static void* DeleteTest(void* arg) {
    PerformanceTest* test = (PerformanceTest*)arg;
    delete test;
    return nullptr;
}

void Test(int thread_num, int attachment_size) {
    std::cout << "[Threads: " << thread_num
        << ", Depth: " << FLAGS_queue_depth
        << ", Attachment: " << attachment_size << "B"
        << ", RDMA: " << (FLAGS_use_rdma ? "yes" : "no")
        << ", GDR: " << (FLAGS_use_gdr ? "yes" : "no")
        << ", Checksum: " << (FLAGS_checksum ? "CRC32C" : "none")
#ifdef BRPC_WITH_GDR
        << ", ConsumeOnGPU: " << (FLAGS_consume_on_gpu ? "yes" : "no")
#endif
        << ", Echo: " << (FLAGS_echo_attachment ? "yes]" : "no]")
        << std::endl;
    g_total_bytes.store(0, butil::memory_order_relaxed);
    g_total_cnt.store(0, butil::memory_order_relaxed);
    std::vector<PerformanceTest*> tests;
    for (int k = 0; k < thread_num; ++k) {
        PerformanceTest* t = new PerformanceTest(attachment_size, FLAGS_echo_attachment, k);
        if (t->Init() < 0) {
            exit(1);
        }
        tests.push_back(t);
    }
    uint64_t start_time = butil::cpuwide_time_us();
    bthread_t tid[thread_num];
    if (FLAGS_expected_qps > 0) {
        bthread_t tid;
        bthread_start_background(&tid, &BTHREAD_ATTR_NORMAL, GenerateToken, nullptr);
    }
    for (int k = 0; k < thread_num; ++k) {
        bthread_start_background(&tid[k], &BTHREAD_ATTR_NORMAL,
                PerformanceTest::RunTest, tests[k]);
    }
    for (int k = 0; k < thread_num; ++k) {
        while (!tests[k]->IsStop()) {
            bthread_usleep(10000);
        }
    }
    uint64_t end_time = butil::cpuwide_time_us();
    double throughput = g_total_bytes / 1.048576 / (end_time - start_time);
    if (FLAGS_test_iterations == 0) {
        std::cout << "Avg-Latency: " << g_latency_recorder.latency(10)
            << ", 90th-Latency: " << g_latency_recorder.latency_percentile(0.9)
            << ", 99th-Latency: " << g_latency_recorder.latency_percentile(0.99)
            << ", 99.9th-Latency: " << g_latency_recorder.latency_percentile(0.999)
            << ", Throughput: " << throughput << "MB/s"
            << ", QPS: " << (g_total_cnt.load(butil::memory_order_relaxed) * 1000 / (end_time - start_time)) << "k"
            << ", Server CPU-utilization: " << g_server_cpu_recorder.latency(10) << "\%"
            << ", Client CPU-utilization: " << g_client_cpu_recorder.latency(10) << "\%"
            << std::endl;
    } else {
        std::cout << " Throughput: " << throughput << "MB/s" << std::endl;
    }
    g_stop = true;
    for (int k = 0; k < thread_num; ++k) {
        bthread_start_background(&tid[k], &BTHREAD_ATTR_NORMAL, DeleteTest, tests[k]);
    }
}

int main(int argc, char* argv[]) {
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);

    // Initialize RDMA environment in advance.
    if (FLAGS_use_gdr && !FLAGS_use_rdma) {
        LOG(ERROR) << "--use_gdr requires --use_rdma to be enabled";
        return -1;
    }
#ifdef BRPC_WITH_GDR
    if (FLAGS_consume_on_gpu) {
        // Consuming the response attachment on the GPU only makes sense when
        // this end receives it into device memory (GDR) and the server echoes
        // it back as a device attachment.
        if (!FLAGS_use_gdr) {
            LOG(ERROR) << "--consume_on_gpu requires --use_gdr to be enabled";
            return -1;
        }
        if (!FLAGS_echo_attachment) {
            LOG(ERROR) << "--consume_on_gpu requires --echo_attachment to be enabled";
            return -1;
        }
    }
#endif
    if (FLAGS_use_rdma) {
        brpc::rdma::GlobalRdmaInitializeOrDie();
    }
#ifdef BRPC_WITH_GDR
    if (FLAGS_use_gdr) {
        brpc::rdma::GlobalGdrInitializeOrDie();
    }
#endif

    brpc::StartDummyServerAt(FLAGS_dummy_port);

    std::string::size_type pos1 = 0;
    std::string::size_type pos2 = FLAGS_servers.find('+');
    while (pos2 != std::string::npos) {
        g_servers.push_back(FLAGS_servers.substr(pos1, pos2 - pos1));
        pos1 = pos2 + 1;
        pos2 = FLAGS_servers.find('+', pos1);
    }
    g_servers.push_back(FLAGS_servers.substr(pos1));

    if (FLAGS_thread_num > 0 && FLAGS_attachment_size >= 0) {
        Test(FLAGS_thread_num, FLAGS_attachment_size);
    } else if (FLAGS_thread_num <= 0 && FLAGS_attachment_size >= 0) {
        for (int i = 1; i <= FLAGS_max_thread_num; i *= 2) {
            Test(i, FLAGS_attachment_size);
        }
    } else if (FLAGS_thread_num > 0 && FLAGS_attachment_size < 0) {
        for (int i = 1; i <= 1024; i *= 4) {
            Test(FLAGS_thread_num, i);
        }
    } else {
        for (int j = 1; j <= 1024; j *= 4) {
            for (int i = 1; i <= FLAGS_max_thread_num; i *= 2) {
                Test(i, j);
            }
        }
    }

    return 0;
}

#else

int main(int argc, char* argv[]) {
    LOG(ERROR) << " brpc is not compiled with rdma. To enable it, please refer to https://github.com/apache/brpc/blob/master/docs/en/rdma.md";
    return 0;
}

#endif
