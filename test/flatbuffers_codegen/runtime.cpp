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

#include "echo.brpc.fb.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include "brpc/channel.h"
#include "brpc/closure_guard.h"
#include "brpc/details/controller_private_accessor.h"
#include "brpc/input_message_base.h"
#include "brpc/policy/flatbuffers_protocol.h"
#include "brpc/policy/flatbuffers_rpc_meta_generated.h"
#include "brpc/policy/most_common_message.h"
#include "brpc/server.h"
#include "brpc/socket.h"
#include "butil/raw_pack.h"
#include "butil/time.h"

namespace {

#define CODEGEN_CHECK(condition) \
    do { \
        if (!(condition)) { \
            throw std::runtime_error("check failed: " #condition); \
        } \
    } while (0)

using brpc::flatbuffers::Message;
using brpc::flatbuffers::MessageBuilder;
using brpc::flatbuffers::MethodDescriptor;
using brpc::flatbuffers::ServiceDescriptor;
using codegen::example::Alignment;
using codegen::example::Batch;
using codegen::example::Bulk;
using codegen::example::Echo;
using codegen::example::Node;
using codegen::example::Numbers;
using codegen::example::Other;
using codegen::example::Request;
using codegen::example::Response;
using codegen::example::Samples;
using google::protobuf::Closure;
using google::protobuf::RpcController;

class Controller : public RpcController {
public:
    void Reset() override { failures = 0; error.clear(); }
    bool Failed() const override { return failures != 0; }
    std::string ErrorText() const override { return error; }
    void StartCancel() override {}
    void SetFailed(const std::string& reason) override { ++failures; error = reason; }
    bool IsCanceled() const override { return false; }
    void NotifyOnCancel(Closure*) override {}
    int failures = 0;
    std::string error;
};

class Done : public Closure {
public:
    void Run() override { ++runs; }
    int runs = 0;
};

class DeletingDone : public Closure {
public:
    explicit DeletingDone(int* runs) : runs_(runs) {}
    void Run() override { ++*runs_; delete this; }
private:
    int* runs_;
};

Message MakeRequest(const char* text) {
    MessageBuilder builder;
    const auto value = text ? builder.CreateString(text) :
                             ::flatbuffers::Offset<::flatbuffers::String>();
    builder.Finish(codegen::example::CreateRequest(builder, value));
    return builder.ReleaseMessage();
}

class Implementation : public Echo {
public:
    void Repeat(RpcController*, const Message* request,
                Message* response, Closure* done) override {
        ++calls;
        selected = 41;
        Reply(request, response, done);
    }
    void Inspect(RpcController*, const Message* request,
                 Message* response, Closure* done) override {
        ++calls;
        selected = 7;
        Reply(request, response, done);
    }
    void Reply(const Message* request, Message* response, Closure* done) {
        const auto* input = request->GetRoot<Request>();
        MessageBuilder builder;
        const auto value = input->text() ? builder.CreateString(input->text()->str()) :
                                          ::flatbuffers::Offset<::flatbuffers::String>();
        builder.Finish(codegen::example::CreateResponse(builder, value));
        *response = builder.ReleaseMessage();
        if (done) {
            done->Run();
        }
    }
    int calls = 0;
    int selected = -1;
};

class LocalChannel : public brpc::flatbuffers::RpcChannel {
public:
    explicit LocalChannel(Echo* service, int* destroyed = nullptr)
        : service_(service), destroyed_(destroyed) {}
    ~LocalChannel() override { if (destroyed_) { ++*destroyed_; } }
    void FBCallMethod(const MethodDescriptor* method, RpcController* controller,
                      const Message* request, Message* response, Closure* done) override {
        last_method = method;
        service_->FBCallMethod(method, controller, request, response, done);
    }
    const MethodDescriptor* last_method = nullptr;
private:
    Echo* service_;
    int* destroyed_;
};

void TestConcurrentDescriptors() {
    const int thread_count = 24;
    std::atomic<bool> start(false);
    std::atomic<int> invalid(0);
    std::vector<const ServiceDescriptor*> descriptors(thread_count);
    std::vector<std::thread> threads;
    for (int i = 0; i < thread_count; ++i) {
        threads.emplace_back([&, i] {
            while (!start.load()) {
                std::this_thread::yield();
            }
            for (int n = 0; n < 1000; ++n) {
                descriptors[i] = Echo::descriptor();
                if (descriptors[i]->method_count() != 2 ||
                    descriptors[i]->method(0)->index() != 41 ||
                    descriptors[i]->method(1)->index() != 7) {
                    ++invalid;
                }
            }
        });
    }
    start.store(true);
    for (auto& thread : threads) {
        thread.join();
    }
    CODEGEN_CHECK(invalid.load() == 0);
    for (const auto* descriptor : descriptors) {
        CODEGEN_CHECK(descriptor == descriptors.front());
    }
    const auto* descriptor = descriptors.front();
    CODEGEN_CHECK(descriptor->full_name() == "codegen.example.Echo");
    CODEGEN_CHECK(descriptor->FindMethodByIndex(41) == descriptor->method(0));
    CODEGEN_CHECK(descriptor->FindMethodByIndex(7) == descriptor->method(1));
    CODEGEN_CHECK(descriptor->FindMethodByIndex(0) == nullptr);
    CODEGEN_CHECK(descriptor->method(0)->service() == descriptor);
}

void TestSchemaAlignment() {
    const auto* descriptor = Alignment::descriptor();
    const auto check = [descriptor](int id, size_t request, size_t response) {
        const auto* method = descriptor->FindMethodByIndex(id);
        CODEGEN_CHECK(method);
        CODEGEN_CHECK(method->request_alignment() == request);
        CODEGEN_CHECK(method->response_alignment() == response);
    };
    check(19, 8, 8);    // int64 and double
    check(3, 4, 8);     // string and vector of int64
    check(11, 8, 16);   // union and recursive table
    check(23, 32, 64);  // force-aligned vectors of structs and bytes
    check(27, 16, 8);   // vector of unions containing a struct
    check(31, 16, 8);   // nested FlatBuffer and FlexBuffer
    check(37, 64, 4);   // force-aligned byte vector
}

void TestNumberAlignment(const Message& numbers) {
    const auto* method = Alignment::descriptor()->FindMethodByIndex(19);
    alignas(64) uint8_t bytes[64];
    CODEGEN_CHECK(numbers.size() + 8 <= sizeof(bytes));
    // Include the odd offset a preceding attachment can leave behind.
    for (size_t offset : {8u, 4u, 3u}) {
        auto* payload = bytes + offset;
        std::memcpy(payload, numbers.data(), numbers.size());
        butil::IOBuf wire;
        CODEGEN_CHECK(wire.append_user_data(
            payload, numbers.size(), [](void*) {}) == 0);
        Message parsed;
        CODEGEN_CHECK(parsed.parse_msg_from_iobuf(
            wire, numbers.size(), 0, method->request_alignment()));
        if (offset == 8) {
            CODEGEN_CHECK(parsed.data() == payload);
        } else {
            CODEGEN_CHECK(reinterpret_cast<uintptr_t>(parsed.data()) % 64 == 0);
        }
        CODEGEN_CHECK(parsed.Verify<Numbers>());
        const auto* input = parsed.GetRoot<Numbers>();
        CODEGEN_CHECK(input->count() == 42 && input->ratio() == 1.25);
    }
}

void FinishBulk(MessageBuilder& builder) {
    const uint8_t bytes[] = {64};
    builder.PreAlign(sizeof(bytes), 64);
    builder.Finish(codegen::example::CreateBulk(
        builder, builder.CreateVector(bytes, sizeof(bytes))));
}

void TestConsecutiveFrames() {
    const bool profiling = butil::IsIOBufProfilerEnabled();
    for (int id : {3, 19, 37}) {
        const auto* method = Alignment::descriptor()->FindMethodByIndex(id);
        const size_t alignment = method->request_alignment();
        butil::iobuf::remove_tls_block_chain();
        butil::IOBuf prefix;
        CODEGEN_CHECK(prefix.append("abc", 3) == 0);
        MessageBuilder builder(256);
        if (id == 3) {
            builder.Finish(codegen::example::CreateRequest(
                builder, builder.CreateString("abc")));
        } else if (id == 19) {
            builder.Finish(codegen::example::CreateNumbers(builder, 42, 1.25));
        } else {
            FinishBulk(builder);
        }
        const Message request = builder.ReleaseMessage();
        brpc::Controller cntl;
        brpc::ControllerPrivateAccessor(&cntl).set_flatbuffers_method(method);
        butil::IOBuf serialized;
        brpc::policy::SerializeFlatBuffersRequest(&serialized, &cntl, &request);
        CODEGEN_CHECK(!cntl.Failed());
        const auto* builder_block =
            butil::IOBufPrivateAccessor::block_ref(serialized, 0)->block;
        CODEGEN_CHECK(builder_block ==
                      butil::IOBufPrivateAccessor::block_ref(prefix, 0)->block);
        CODEGEN_CHECK(reinterpret_cast<uintptr_t>(
            builder_block->data + builder_block->size) % 64 == 0);

        butil::IOBuf packed;
        brpc::policy::PackFlatBuffersRequest(
            &packed, nullptr, 42, nullptr, &cntl, serialized, nullptr);
        CODEGEN_CHECK(!cntl.Failed());
        if (profiling && alignment == 64) {
            // Profiling discards the builder's block from TLS. Supply an
            // aligned start for the independent receive block in this case.
            const auto* head = butil::iobuf::get_g_tls_data()->block_head;
            CODEGEN_CHECK(head);
            const auto cursor = reinterpret_cast<uintptr_t>(head->data + head->size);
            CODEGEN_CHECK(butil::IOBuf().resize(-cursor & 63) == 0);
        }

        // Receive consecutive frames in a single block.
        // Appending the packed IOBuf directly would retain the sender's slices.
        constexpr int kFrameCount = 4;
        const std::string frame = packed.to_string();
        butil::IOBuf stream;
        for (int i = 0; i < kFrameCount; ++i) {
            CODEGEN_CHECK(stream.append(frame) == 0);
        }
        CODEGEN_CHECK(stream.backing_block_num() == 1);
        const auto* block = butil::IOBufPrivateAccessor::block_ref(stream, 0)->block;
        CODEGEN_CHECK(block->cap + sizeof(*block) == 8192);
        if (!profiling) {
            CODEGEN_CHECK(block == builder_block);
        }

        const auto* start = reinterpret_cast<const uint8_t*>(
            stream.backing_block(0).data());
        bool saw_non_64_aligned_payload = false;
        for (int i = 0; i < kFrameCount; ++i) {
            auto result = brpc::policy::ParseFlatBuffersMessage(
                &stream, nullptr, false, nullptr);
            CODEGEN_CHECK(result.is_ok());
            brpc::DestroyingPtr<brpc::policy::MostCommonMessage> parsed(
                static_cast<brpc::policy::MostCommonMessage*>(result.message()));
            Message decoded;
            CODEGEN_CHECK(decoded.parse_msg_from_iobuf(
                parsed->payload, request.size(), 0, alignment));
            CODEGEN_CHECK(decoded.data() == start + i * frame.size() + 64);
            CODEGEN_CHECK(std::memcmp(decoded.data(), request.data(),
                                      request.size()) == 0);
            const auto address = reinterpret_cast<uintptr_t>(decoded.data());
            CODEGEN_CHECK(address % alignment == 0);
            if (id == 37) {
                CODEGEN_CHECK(decoded.Verify<Bulk>());
                const auto* bytes = decoded.GetRoot<Bulk>()->bytes();
                CODEGEN_CHECK(reinterpret_cast<uintptr_t>(bytes->Data()) % 64 == 0);
            }
            saw_non_64_aligned_payload |= address % 64 != 0;
        }
        CODEGEN_CHECK(stream.empty());
        CODEGEN_CHECK(saw_non_64_aligned_payload == (alignment < 64));
    }
}

// Place a complete single-block FRPC frame around a payload at a known
// offset modulo 64. The caller keeps the storage alive through dispatch.
struct Frame {
    alignas(64) uint8_t bytes[320];
    uint8_t* payload;

    brpc::InputMessageBase* Parse(const ::flatbuffers::FlatBufferBuilder& meta,
                                  const Message& message, size_t offset) {
        alignas(4) char header[12] = "FRPC";
        const size_t body_size = meta.GetSize() + message.size();
        butil::RawPacker(header + 4).pack32(body_size).pack32(meta.GetSize());
        CODEGEN_CHECK(sizeof(header) + meta.GetSize() <= 128);
        CODEGEN_CHECK(offset + message.size() <= sizeof(bytes) - 128);
        payload = bytes + 128 + offset;
        auto* start = payload - meta.GetSize() - sizeof(header);
        std::memcpy(start, header, sizeof(header));
        std::memcpy(start + sizeof(header), meta.GetBufferPointer(), meta.GetSize());
        std::memcpy(payload, message.data(), message.size());
        butil::IOBuf wire;
        CODEGEN_CHECK(wire.append_user_data(
            start, sizeof(header) + body_size, [](void*) {}) == 0);
        auto result = brpc::policy::ParseFlatBuffersMessage(
            &wire, nullptr, false, nullptr);
        CODEGEN_CHECK(result.is_ok());
        result.message()->_received_us = butil::cpuwide_time_us();
        return result.message();
    }

    void CheckStorage(const Message& message, size_t alignment) const {
        if (reinterpret_cast<uintptr_t>(payload) % alignment == 0) {
            CODEGEN_CHECK(message.data() == payload);
        } else {
            CODEGEN_CHECK(message.data() != payload);
            CODEGEN_CHECK(reinterpret_cast<uintptr_t>(message.data()) % 64 == 0);
        }
    }
};

template <typename T, typename Check>
void TestResponseSharing(int id, const Message& message, size_t alignment, Check check) {
    const auto* method = Alignment::descriptor()->FindMethodByIndex(id);
    for (size_t offset : {alignment, alignment / 2}) {
        Frame frame;
        Message response;
        brpc::Controller cntl;
        cntl._response = &response;
        brpc::ControllerPrivateAccessor(&cntl).set_flatbuffers_method(method);
        ::flatbuffers::FlatBufferBuilder meta;
        meta.Finish(brpc_frpc::CreateResponseMeta(
            meta, 0, message.size(), 0, cntl.call_id().value));
        brpc::policy::ProcessFlatBuffersResponse(frame.Parse(meta, message, offset));
        CODEGEN_CHECK(!cntl.Failed());
        frame.CheckStorage(response, alignment);
        CODEGEN_CHECK(response.Verify<T>());
        check(response.GetRoot<T>());
    }
}

void TestWireAlignment() {
    class Measurements : public Alignment {
    public:
        Frame frame;
        bool invoked = false;

        void Read(RpcController* controller, const Message* request,
                  Message*, Closure* done) override {
            brpc::ClosureGuard guard(done);
            // This injected request has no peer to receive a reply.
            static_cast<brpc::Controller*>(controller)->CloseConnection("test complete");
            frame.CheckStorage(*request, 4);
            invoked = true;
        }

        void Pack(RpcController* controller, const Message* request,
                  Message*, Closure* done) override {
            brpc::ClosureGuard guard(done);
            static_cast<brpc::Controller*>(controller)->CloseConnection("test complete");
            frame.CheckStorage(*request, 32);
            const auto* block = request->GetRoot<Batch>()->blocks()->Get(0);
            CODEGEN_CHECK(reinterpret_cast<uintptr_t>(block) % 32 == 0);
            CODEGEN_CHECK(block->bytes()->Get(0) == 16);
            invoked = true;
        }

        void Measure(RpcController* controller, const Message* request,
                     Message* response, Closure* done) override {
            brpc::ClosureGuard guard(done);
            if (reinterpret_cast<uintptr_t>(request->data()) % 8 != 0) {
                controller->SetFailed("Misaligned request");
                return;
            }
            const auto* input = request->GetRoot<Numbers>();
            MessageBuilder builder;
            builder.Finish(codegen::example::CreateNumbers(
                builder, input->count() + 1, input->ratio() * 2));
            *response = builder.ReleaseMessage();
            auto* cntl = static_cast<brpc::Controller*>(controller);
            cntl->response_attachment().append(cntl->request_attachment());
        }
    } service;
    Implementation echo;
    brpc::Server server;
    CODEGEN_CHECK(server.AddFlatBuffersService(
        &echo, brpc::SERVER_DOESNT_OWN_SERVICE) == 0);
    CODEGEN_CHECK(server.AddFlatBuffersService(
        &service, brpc::SERVER_DOESNT_OWN_SERVICE) == 0);
    CODEGEN_CHECK(server.Start("127.0.0.1:0", nullptr) == 0);

    const auto inject = [&](int method_id, const Message& message, size_t offset) {
        ::flatbuffers::FlatBufferBuilder meta;
        meta.Finish(brpc_frpc::CreateRequestMeta(
            meta, Alignment::descriptor()->index(), method_id, message.size()));
        auto* request_frame = service.frame.Parse(meta, message, offset);
        request_frame->_arg = &server;
        brpc::SocketId id;
        CODEGEN_CHECK(brpc::Socket::Create(brpc::SocketOptions(), &id) == 0);
        CODEGEN_CHECK(brpc::Socket::Address(id, &request_frame->_socket) == 0);
        request_frame->socket()->PostponeEOF();
        service.invoked = false;
        brpc::policy::ProcessFlatBuffersRequest(request_frame);
        CODEGEN_CHECK(service.invoked);
    };

    // Read requires 4-byte request alignment and 8-byte response alignment.
    Message text = MakeRequest("hello");
    inject(3, text, 4);
    MessageBuilder builder;
    const int64_t values[] = {42};
    builder.Finish(codegen::example::CreateSamples(
        builder, builder.CreateVector(values, 1)));
    TestResponseSharing<Samples>(3, builder.ReleaseMessage(), 8, [](const Samples* root) {
        CODEGEN_CHECK(root->values()->Get(0) == 42);
    });

    const uint8_t bytes16[16] = {16};
    const codegen::example::Block16 block16(bytes16);
    builder.Finish(codegen::example::CreateNode(builder, 0, &block16));
    TestResponseSharing<Node>(11, builder.ReleaseMessage(), 16, [](const Node* root) {
        CODEGEN_CHECK(reinterpret_cast<uintptr_t>(root->block()) % 16 == 0);
        CODEGEN_CHECK(root->block()->bytes()->Get(0) == 16);
    });

    // PreAlign works even when ForceVectorAlignment caps the alignment
    // at 16 or 32 in the selected FlatBuffers release.
    builder.PreAlign(sizeof(block16), 32);
    builder.Finish(codegen::example::CreateBatch(
        builder, builder.CreateVectorOfStructs(&block16, 1)));
    Message batch = builder.ReleaseMessage();
    inject(23, batch, 32);
    inject(23, batch, 16);

    FinishBulk(builder);
    TestResponseSharing<Bulk>(23, builder.ReleaseMessage(), 64, [](const Bulk* root) {
        CODEGEN_CHECK(reinterpret_cast<uintptr_t>(root->bytes()->Data()) % 64 == 0);
        CODEGEN_CHECK(root->bytes()->Get(0) == 64);
    });

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = "fb_rpc";
    options.connection_type = "single";
    options.timeout_ms = 1500;
    options.connect_timeout_ms = 1500;
    options.max_retry = 0;
    CODEGEN_CHECK(channel.Init(server.listen_address(), &options) == 0);

    // Exercise both four- and eight-byte schemas on the same connection.
    Echo::Stub echo_stub(&channel);
    brpc::Controller echo_cntl;
    Message reply;
    echo_stub.Repeat(&echo_cntl, &text, &reply, nullptr);
    CODEGEN_CHECK(!echo_cntl.Failed());
    CODEGEN_CHECK(reply.Verify<Response>());
    CODEGEN_CHECK(reply.GetRoot<Response>()->text()->str() == "hello");

    Alignment::Stub stub(&channel);
    builder.Finish(codegen::example::CreateNumbers(builder, 42, 1.25));
    Message request = builder.ReleaseMessage();
    TestNumberAlignment(request);
    // An odd attachment can leave the following frame unaligned in the same block.
    for (const char* attachment : {"", "odd", ""}) {
        brpc::Controller cntl;
        cntl.request_attachment().append(attachment);
        Message response;
        stub.Measure(&cntl, &request, &response, nullptr);
        CODEGEN_CHECK(!cntl.Failed());
        CODEGEN_CHECK(reinterpret_cast<uintptr_t>(response.data()) % 8 == 0);
        CODEGEN_CHECK(response.Verify<Numbers>());
        const auto* output = response.GetRoot<Numbers>();
        CODEGEN_CHECK(output->count() == 43);
        CODEGEN_CHECK(output->ratio() == 2.5);
        CODEGEN_CHECK(cntl.response_attachment().to_string() == attachment);
    }
    server.Stop(0);
    server.Join();
}

void ExpectFailure(const std::function<void(Controller*, Done*)>& call) {
    Controller controller;
    Done done;
    call(&controller, &done);
    CODEGEN_CHECK(controller.Failed());
    CODEGEN_CHECK(controller.failures == 1);
    CODEGEN_CHECK(!controller.ErrorText().empty());
    CODEGEN_CHECK(done.runs == 1);
}

void TestDispatchAndErrors() {
    Implementation service;
    LocalChannel channel(&service);
    Echo::Stub stub(&channel);
    const auto* descriptor = Echo::descriptor();
    CODEGEN_CHECK(stub.GetDescriptor() == descriptor);
    CODEGEN_CHECK(stub.channel() == &channel);
    for (const char* text : {static_cast<const char*>(nullptr), "hello"}) {
        Message request = MakeRequest(text);
        for (int position = 0; position < 2; ++position) {
            Controller controller;
            Done done;
            Message response;
            if (position == 0) {
                stub.Repeat(&controller, &request, &response, &done);
            } else {
                stub.Inspect(&controller, &request, &response, &done);
            }
            CODEGEN_CHECK(!controller.Failed());
            CODEGEN_CHECK(done.runs == 1);
            CODEGEN_CHECK(channel.last_method == descriptor->method(position));
            CODEGEN_CHECK(service.selected == (position == 0 ? 41 : 7));
            CODEGEN_CHECK(response.Verify<Response>());
            const auto* output = response.GetRoot<Response>();
            CODEGEN_CHECK(text ? output->text() && output->text()->str() == text :
                         output->text() == nullptr);
        }
    }
    const int calls = service.calls;
    Message request = MakeRequest(nullptr);
    Message response;
    Message invalid;
    const MethodDescriptor unknown("Unknown", descriptor, 99);
    const MethodDescriptor forged("Forged", descriptor, 41);
    for (const auto* method : {static_cast<const MethodDescriptor*>(nullptr),
            Other::descriptor()->method(0), &unknown, &forged}) {
        ExpectFailure([&](Controller* controller, Done* done) {
            service.FBCallMethod(method, controller, &request, &response, done);
        });
    }
    for (int position = 0; position < 2; ++position) {
        ExpectFailure([&](Controller* controller, Done* done) {
            service.FBCallMethod(descriptor->method(position), controller,
                                 &invalid, &response, done);
        });
    }
    ExpectFailure([&](Controller* controller, Done* done) {
        service.FBCallMethod(descriptor->method(0), controller, nullptr, &response, done);
    });
    ExpectFailure([&](Controller* controller, Done* done) {
        service.FBCallMethod(descriptor->method(0), controller, &request, nullptr, done);
    });
    CODEGEN_CHECK(service.calls == calls);

    Echo unimplemented;
    for (int position = 0; position < 2; ++position) {
        ExpectFailure([&](Controller* controller, Done* done) {
            unimplemented.FBCallMethod(descriptor->method(position), controller,
                                       &request, &response, done);
        });
    }
    ExpectFailure([&](Controller* controller, Done* done) {
        unimplemented.Repeat(controller, &request, &response, done);
    });
    Echo::Stub disconnected(nullptr);
    ExpectFailure([&](Controller* controller, Done* done) {
        disconnected.Repeat(controller, &request, &response, done);
    });
    // The brpc::Channel overload goes through the library adapter; a null
    // channel must leave the stub disconnected rather than crash.
    Echo::Stub null_channel(static_cast<brpc::Channel*>(nullptr),
                            brpc::flatbuffers::Service::STUB_OWNS_CHANNEL);
    CODEGEN_CHECK(null_channel.channel() == nullptr);
    ExpectFailure([&](Controller* controller, Done* done) {
        null_channel.Repeat(controller, &request, &response, done);
    });
    ExpectFailure([&](Controller* controller, Done* done) {
        disconnected.Inspect(controller, &request, &response, done);
    });
    Controller controller;
    service.FBCallMethod(nullptr, &controller, &request, &response, nullptr);
    CODEGEN_CHECK(controller.failures == 1);
    Done done;
    service.FBCallMethod(nullptr, nullptr, &request, &response, &done);
    CODEGEN_CHECK(done.runs == 1);
    int deleted_runs = 0;
    service.FBCallMethod(nullptr, nullptr, &request, &response,
                         new DeletingDone(&deleted_runs));
    CODEGEN_CHECK(deleted_runs == 1);
}

void TestOwnershipAndAsyncCompletion() {
    Implementation service;
    int destroyed = 0;
    {
        Echo::Stub owner(new LocalChannel(&service, &destroyed),
                         brpc::flatbuffers::Service::STUB_OWNS_CHANNEL);
    }
    CODEGEN_CHECK(destroyed == 1);
    {
        LocalChannel borrowed(&service, &destroyed);
        {
            Echo::Stub stub(&borrowed);
        }
        CODEGEN_CHECK(destroyed == 1);
    }
    CODEGEN_CHECK(destroyed == 2);

    class Deferred : public Echo {
    public:
        void Repeat(RpcController*, const Message*, Message*, Closure* done) override {
            pending = done;
        }
        Closure* pending = nullptr;
    } deferred;
    Message request = MakeRequest(nullptr);
    Message response;
    Controller controller;
    Done done;
    deferred.FBCallMethod(Echo::descriptor()->method(0), &controller,
                          &request, &response, &done);
    CODEGEN_CHECK(!controller.Failed());
    CODEGEN_CHECK(done.runs == 0);
    CODEGEN_CHECK(deferred.pending == &done);
    deferred.pending->Run();
    CODEGEN_CHECK(done.runs == 1);
}

}  // namespace

int main() {
    try {
        TestConcurrentDescriptors();
        TestSchemaAlignment();
        TestConsecutiveFrames();
        TestWireAlignment();
        TestDispatchAndErrors();
        TestOwnershipAndAsyncCompletion();
        std::cout << "Descriptor, sparse dispatch, verifier, callback and ownership checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
