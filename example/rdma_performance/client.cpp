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
#include <string.h>
#include <string>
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
            " app-owned GPU buffer (D2D) and use them on the GPU. It also"
            " refills the device attachment with a fresh replayable pattern on"
            " every request and verifies the echoed bytes against it, since the"
            " device attachment is outside the CRC32C coverage (only meaningful"
            " with --use_gdr and --echo_attachment)");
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
#ifdef BRPC_WITH_GDR
// Responses whose device attachment was verified against the pattern sent.
butil::atomic<uint64_t> g_verified_cnt;
#endif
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
        , _pending(0)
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
                _device_attachment_size = attachment_size;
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

    // Number of requests whose response handler (including re-sends it may
    // issue) has not fully returned yet. Test() drains this before deleting
    // the test objects.
    inline int PendingCount() const {
        return _pending.load(butil::memory_order_relaxed);
    }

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

    // Fill `n' bytes at `buf' with a pseudo-random pattern derived only from
    // `seed'. Every request gets its own seed so a response can never be
    // matched against a stale pattern left over by an earlier request.
    static void FillPattern(void* buf, size_t n, uint32_t seed) {
        uint8_t* p = static_cast<uint8_t*>(buf);
        // xorshift32: cheap, and spreads a single changed seed over the whole
        // buffer so any truncation, gap or stale-block reuse shows up.
        uint32_t x = seed | 1u;
        for (size_t i = 0; i < n; ++i) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            p[i] = static_cast<uint8_t>(x);
        }
    }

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
            // Ask the server to checksum the request (incl. the attachments)
            // and let the client verify the response. checksum_with_attachment
            // covers BOTH the host and the device attachment: the device bytes
            // are D2H-copied for the CRC computation only (the frame itself
            // still sends them zero-copy from device memory).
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
            // The device attachment IS covered by checksum_with_attachment
            // (the bytes are D2H-copied for the CRC computation only).
            // --consume_on_gpu additionally refills the range with a fresh
            // pattern for every request and verifies the echoed bytes against
            // the copy kept in `_host_pattern'. The range is registered with
            // the NIC and must stay put, so the pattern is staged on the host
            // and copied in.
            //
            // One registered range is shared by all in-flight requests, so a
            // refill can only be matched to its own response when at most one
            // request is outstanding; main() rejects --queue_depth > 1.
            if (FLAGS_consume_on_gpu) {
                _host_pattern.resize(_device_attachment_size);
                FillPattern(&_host_pattern[0], _device_attachment_size,
                            _next_seed++);
                if (cudaMemcpy(_addr, &_host_pattern[0],
                               _device_attachment_size,
                               cudaMemcpyHostToDevice) != cudaSuccess) {
                    LOG(ERROR) << "Fail to fill the device attachment";
                    delete closure->cntl;
                    delete closure->resp;
                    delete closure;
                    _stop = true;
                    return;
                }
            }
            closure->cntl->request_device_attachment() = _device_attachment;
        }
#endif
        // Count the request bytes actually sent. The device attachment
        // stays valid in the controller across Write (the endpoint keeps the
        // blocks alive via shared_ptr), but it is cleared when the controller
        // is reset, so count it here before the call.
        size_t sent_bytes = closure->cntl->request_attachment().size();
#if BRPC_WITH_GDR
        sent_bytes += closure->cntl->request_device_attachment().size();
#endif
        g_total_bytes.fetch_add(sent_bytes, butil::memory_order_relaxed);
        closure->test = this;
        // Count this request as in-flight before issuing it. The response
        // handler (and every handler of the re-sent request chain it may
        // start) decrements the counter only when it fully returns, so
        // Test() can wait for the handlers to drain before deleting this
        // object.
        _pending.fetch_add(1, butil::memory_order_relaxed);
        google::protobuf::Closure* done = brpc::NewCallback(&HandleResponse, closure);
        test::PerfTestService_Stub stub(_channel);
        stub.Test(closure->cntl, &request, closure->resp, done);
    }

    static void HandleResponse(RespClosure* closure) {
        // Decrement the in-flight count on every exit of this handler,
        // including the re-send at the bottom (SendRequest re-increments it
        // before the request is issued, so the counter never drops to zero
        // across the re-send transition). This keeps `closure->test' alive:
        // Test() deletes the test objects only after the counter drains.
        struct PendingGuard {
            PerformanceTest* test;
            ~PendingGuard() {
                test->_pending.fetch_sub(1, butil::memory_order_relaxed);
            }
        } pending_guard{closure->test};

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

            // The device attachment is outside the CRC32C coverage, so verify
            // it explicitly: the echoed bytes must match the pattern sent for
            // this very request, byte for byte, and be of the expected size.
            VerifyResponseAttachment(closure);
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

#ifdef BRPC_WITH_GDR
    // Compare the echoed device attachment with the pattern this request sent.
    // Runs before the controller is released, while the borrowed blocks of
    // response_device_attachment() are still valid.
    static void VerifyResponseAttachment(RespClosure* closure) {
        const butil::GpuBuf& att =
                closure->cntl->response_device_attachment();
        PerformanceTest* test = closure->test;
        const size_t device_size = test->_device_attachment_size;
        // On the GDR receive path the response device attachment holds ALL
        // attachment bytes: the host attachment first, then the device part
        // (MoveAttachmentsToDeviceGpu moves the whole region without any D2H).
        // response_attachment() stays empty on the GDR path, so host_size is
        // always 0 here; kept for symmetry with the payload layout.
        const size_t host_size = test->_echo_attachment
                ? closure->cntl->response_attachment().size() : 0;
        const size_t expected = host_size + device_size;
        if (att.size() != expected) {
            LOG(ERROR) << "Device attachment size mismatch: got " << att.size()
                       << ", expected " << expected << " (host " << host_size
                       << " + device " << device_size << ")";
            test->_stop = true;
            return;
        }
        if (device_size == 0) {
            return;
        }
        // Gather the (possibly non-contiguous) device blocks back to the host
        // so they can be compared with the bytes that were sent.
        test->_recv_pattern.resize(device_size);
        if (att.copy_from_gpu(&test->_recv_pattern[0], device_size, host_size,
                              /*to_gpu=*/false) != device_size) {
            LOG(ERROR) << "Fail to copy the response attachment to the host";
            test->_stop = true;
            return;
        }
        // Compare against the very bytes that were sent: `_host_pattern' still
        // holds them because --queue_depth 1 keeps at most one request in
        // flight, so the next refill cannot have overwritten it yet.
        const char* expected_bytes = &test->_host_pattern[0];
        const char* got = &test->_recv_pattern[0];
        if (memcmp(got, expected_bytes, device_size) != 0) {
            // Locate the first difference to make the failure actionable.
            size_t i = 0;
            while (i < device_size && got[i] == expected_bytes[i]) {
                ++i;
            }
            LOG(ERROR) << "Device attachment corrupted at byte " << i
                       << ": got " << static_cast<unsigned>(
                               static_cast<uint8_t>(got[i]))
                       << ", expected " << static_cast<unsigned>(
                               static_cast<uint8_t>(expected_bytes[i]));
            test->_stop = true;
            return;
        }
        g_verified_cnt.fetch_add(1, butil::memory_order_relaxed);
    }
#endif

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
    // Size of that range; kept separately because the GpuBuf above is moved
    // out of the controller once a request is written.
    size_t _device_attachment_size = 0;
    // Host copy of the pattern currently in the device range: generated here,
    // copied to the device for the request, and used as the reference when the
    // echoed response is compared.
    std::vector<char> _host_pattern;
    // Host buffer the response is gathered into before comparison. Kept apart
    // from `_host_pattern' so a comparison never reads the bytes that the
    // reference is still pointing at.
    std::vector<char> _recv_pattern;
    // Seed source for the per-request pattern; only used when
    // --consume_on_gpu is on. Safe without a lock because that mode requires
    // --queue_depth 1, so at most one request of this test is in flight.
    uint32_t _next_seed = 1;
#endif
    bool _echo_attachment;
    // Index of the thread owning this instance; used to give every thread its
    // own connection_group so that the channels do not share one socket.
    int _thread_index;
    // Number of requests issued by this test whose response handler has not
    // fully returned yet (a re-sent request counts as issued again before its
    // predecessor's handler returns). Maintained by SendRequest/HandleResponse
    // and drained by Test() before the test objects are deleted.
    butil::atomic<int> _pending;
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
#ifdef BRPC_WITH_GDR
    g_verified_cnt.store(0, butil::memory_order_relaxed);
#endif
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
    // Wait for the in-flight response handlers (and the re-sends they issue)
    // to drain before touching the statistics and deleting the test objects.
    // A handler may still be running for a request whose response arrived
    // after the worker set _stop; deleting its test object underneath it is
    // a use-after-free (seen as a core dump in FillPattern/SendRequest).
    for (int k = 0; k < thread_num; ++k) {
        while (tests[k]->PendingCount() != 0) {
            bthread_usleep(1000);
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
#ifdef BRPC_WITH_GDR
            << (FLAGS_consume_on_gpu
                    ? ", VerifiedAttachments: " +
                      std::to_string(g_verified_cnt.load(butil::memory_order_relaxed))
                    : "")
#endif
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
        // The verification refills the single registered device range before
        // every request and compares the echoed bytes with it. With more than
        // one request in flight the refills would overlap and a response could
        // no longer be matched to the pattern that produced it.
        if (FLAGS_queue_depth != 1) {
            LOG(ERROR) << "--consume_on_gpu requires --queue_depth to be 1";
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
