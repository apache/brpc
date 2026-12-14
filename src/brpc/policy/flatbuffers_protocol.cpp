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

#include "brpc/policy/flatbuffers_protocol.h"

#if BRPC_WITH_FLATBUFFERS
#include <cstring>
#include <limits>
#include <memory>
#include "butil/errno.h"
#include "butil/logging.h"
#include "butil/macros.h"
#include "butil/raw_pack.h"
#include "brpc/controller.h"
#include "brpc/server.h"
#include "brpc/socket.h"
#include "brpc/flatbuffers/message.h"
#include "brpc/flatbuffers/service.h"
#include "brpc/policy/flatbuffers_rpc_meta_generated.h"
#include "brpc/policy/rpc_message.h"
#include "brpc/details/controller_private_accessor.h"
#include "brpc/details/server_private_accessor.h"
#include "brpc/details/usercode_backup_pool.h"

extern "C" void bthread_assign_data(void* data);

namespace brpc {
namespace policy {
namespace {

// The 12-byte header is "FRPC", body_size and meta_size, both in network byte
// order and packed with butil::RawPacker into alignas(4) buffers. The body
// starts with a frpc::RequestMeta or frpc::ResponseMeta table
// (flatbuffers_rpc_meta.fbs) of meta_size bytes.

// Lets a FlatBufferBuilder build the small metadata tables without touching
// the heap. Larger buffers fall back to new[].
class MetaAllocator : public ::flatbuffers::Allocator {
public:
    MetaAllocator() : _in_use(false) {}

    uint8_t* allocate(size_t size) override {
        if (!_in_use && size <= sizeof(_buf)) {
            _in_use = true;
            return _buf;
        }
        return new uint8_t[size];
    }

    void deallocate(uint8_t* p, size_t) override {
        if (p == _buf) {
            _in_use = false;
        } else {
            delete[] p;
        }
    }

    static const size_t kSize{128};

private:
    alignas(8) uint8_t _buf[kSize];
    bool _in_use;
};

// A FlatBufferBuilder for one metadata table. The allocator is declared
// first so that it outlives the builder.
struct MetaBuilder {
    MetaBuilder() : fbb(MetaAllocator::kSize, &allocator, false) {}

    MetaAllocator allocator;
    ::flatbuffers::FlatBufferBuilder fbb;

    DISALLOW_COPY_AND_ASSIGN(MetaBuilder);
};

// Copies `message.meta' into table-aligned storage, verifies the root table
// and any one-sided READ bulk boundary, and fails `socket' on error.
class MetaReader {
public:
    template <typename T>
    const T* ReadFrameMeta(const RpcMessage& message,
                           Socket* socket, int error_code);

private:
    template <typename T>
    const T* Read(const butil::IOBuf& meta) {
        const size_t size = meta.size();
        uint8_t* data = reinterpret_cast<uint8_t*>(_small);
        if (size > sizeof(_small)) {
            _large.reset(new uint64_t[(size + 7) / 8]);
            data = reinterpret_cast<uint8_t*>(_large.get());
        }
        if (size == 0 || meta.copy_to(data, size) != size) {
            return nullptr;
        }
        ::flatbuffers::Verifier verifier(data, size);
        if (!verifier.VerifyBuffer<T>(nullptr)) {
            return nullptr;
        }
        return ::flatbuffers::GetRoot<T>(data);
    }

    uint64_t _small[16];
    std::unique_ptr<uint64_t[]> _large;
};

bool ValidSizes(size_t message_size, size_t attachment_size, size_t meta_size) {
    const size_t limit = static_cast<size_t>(std::numeric_limits<int32_t>::max());
    return message_size <= limit && attachment_size <= limit &&
           meta_size <= limit && message_size <= limit - meta_size &&
           attachment_size <= limit - meta_size - message_size &&
           meta_size + message_size + attachment_size <= FLAGS_max_body_size;
}

// Appends the FRPC header and the metadata table in `meta' to `out'.
int AppendHeaderAndMeta(const MetaBuilder& meta, size_t payload_size,
                        butil::IOBuf* out) {
    const size_t meta_size = meta.fbb.GetSize();
    alignas(4) char header[RpcHeader::SIZE];
    memcpy(header, "FRPC", 4);
    butil::RawPacker(header + 4)
        .pack32(static_cast<uint32_t>(meta_size + payload_size))
        .pack32(static_cast<uint32_t>(meta_size));
    if (out->append(header, sizeof(header)) != 0) {
        return -1;
    }
    return out->append(meta.fbb.GetBufferPointer(), meta_size);
}

void BuildResponseMeta(int error_code, size_t message_size, size_t attachment_size,
                       uint64_t correlation_id, MetaBuilder* meta) {
    meta->fbb.Clear();
    meta->fbb.Finish(frpc::CreateResponseMeta(
        meta->fbb, error_code, static_cast<uint32_t>(message_size),
        static_cast<uint32_t>(attachment_size), correlation_id));
}

bool SerializePayload(const flatbuffers::Message& message, butil::IOBuf* out) {
    butil::IOBuf body;
    if (!message.append_msg_to_iobuf(body)) {
        return false;
    }
    body.pop_front(message.get_meta_size());
    if (body.size() != message.size()) {
        return false;
    }
    out->append(body);
    return true;
}

bool ValidPayloadSizes(uint32_t message_size, uint32_t attachment_size,
                       const RpcMessage& message) {
    const uint32_t limit = static_cast<uint32_t>(std::numeric_limits<int32_t>::max());
    // While a READ is still pending—or after its target allocation was refused—
    // `message.payload' holds only the inline FlatBuffers message.
    const uint32_t local_attachment_size =
        message.read_handle.valid() || message.read_allocation_error != 0 ? 0 : attachment_size;
    return message_size <= limit && attachment_size <= limit &&
           local_attachment_size <= message.payload.size() &&
           message_size == message.payload.size() - local_attachment_size;
}

// Meta arrives in the SEND prefix, so the FRPC and READ bulk boundaries
// can be checked before waiting for the READ completion.
template <typename T>
const T* MetaReader::ReadFrameMeta(const RpcMessage& message,
                                   Socket* socket, int error_code) {
    const T* meta = Read<T>(message.meta);
    if (message.read_bulk_size != 0 &&
        (meta == nullptr || meta->attachment_size() != message.read_bulk_size ||
         !ValidPayloadSizes(meta->message_size(), meta->attachment_size(), message))) {
        if (socket != nullptr) {
            socket->SetFailed(EPROTO, "Invalid FlatBuffers metadata or bulk boundary in READ frame");
        }
        return nullptr;
    }
    if (meta == nullptr && socket != nullptr) {
        socket->SetFailed(error_code, "Invalid FlatBuffers %s metadata",
                          error_code == EREQUEST ? "request" : "response");
    }
    return meta;
}

// One closure owns the request, response, controller and concurrency accounting
// until the application completes, including asynchronous service methods.
class FlatBuffersCall : public google::protobuf::Closure {
public:
    FlatBuffersCall(uint64_t id, int64_t received_us)
        : correlation_id(id), received_us(received_us), cntl(new Controller),
          service(nullptr), method(nullptr), status(nullptr) {}

    ~FlatBuffersCall() override {
        {
            ConcurrencyRemover remover(status, cntl.get(), received_us);
        }
        cntl->CallAfterRpcResp(&request, &response);
    }

    void Run() override {
        std::unique_ptr<FlatBuffersCall> self(this);
        ControllerPrivateAccessor accessor(cntl.get());
        Socket* socket = accessor.get_sending_socket();
        if (cntl->IsCloseConnection()) {
            socket->SetFailed();
            return;
        }

        butil::IOBuf payload;
        size_t attachment_size = 0;
        if (!cntl->Failed()) {
            if (cntl->response_compress_type() != COMPRESS_TYPE_NONE ||
                cntl->response_checksum_type() != CHECKSUM_TYPE_NONE) {
                cntl->SetFailed(ERESPONSE, "FRPC does not support compression or checksums");
            } else if (!SerializePayload(response, &payload)) {
                cntl->SetFailed(ERESPONSE, "Empty or invalid FlatBuffers response");
            } else {
                attachment_size = cntl->response_attachment().size();
            }
        }
        MetaBuilder meta;
        if (!cntl->Failed()) {
            BuildResponseMeta(0, payload.size(), attachment_size, correlation_id, &meta);
            if (!ValidSizes(payload.size(), attachment_size, meta.fbb.GetSize())) {
                cntl->SetFailed(ERESPONSE, "FlatBuffers response is too large");
            }
        }
        if (cntl->Failed()) {
            payload.clear();
            attachment_size = 0;
            BuildResponseMeta(cntl->ErrorCode(), 0, 0, correlation_id, &meta);
        }

        butil::IOBuf wire;
        if (AppendHeaderAndMeta(meta, payload.size() + attachment_size, &wire) != 0) {
            socket->SetFailed(ENOMEM, "Fail to allocate FlatBuffers response header");
            return;
        }
        wire.append(payload);
        if (attachment_size != 0) {
            wire.append(cntl->response_attachment());
        }
        Socket::WriteOptions options;
        options.ignore_eovercrowded = true;
        options.set_read_bulk_size(attachment_size);
        if (socket->Write(&wire, &options) != 0) {
            cntl->SetFailed(errno, "Fail to write FlatBuffers response");
        }
    }

    static void Invoke(void* arg) {
        FlatBuffersCall* call = static_cast<FlatBuffersCall*>(arg);
        call->service->FBCallMethod(call->method, call->cntl.get(),
                                   &call->request, &call->response, call);
    }

    uint64_t correlation_id;
    int64_t received_us;
    std::unique_ptr<Controller, LogErrorTextAndDelete> cntl;
    flatbuffers::Message request;
    flatbuffers::Message response;
    flatbuffers::Service* service;
    const flatbuffers::MethodDescriptor* method;
    MethodStatus* status;

private:
    DISALLOW_COPY_AND_ASSIGN(FlatBuffersCall);
};

}  // namespace

ParseResult ParseFlatBuffersMessage(butil::IOBuf* source, Socket*, bool, const void*) {
    uint32_t words[RpcHeader::SIZE / sizeof(uint32_t)];
    size_t n = source->copy_to(words, sizeof(words));
    RpcHeader header;
    int rc = DecodeRpcHeader(words, n, PROTOCOL_FLATBUFFERS_RPC, &header);
    if (rc != 0) {
        return MakeParseError(rc == EAGAIN ? PARSE_ERROR_NOT_ENOUGH_DATA : PARSE_ERROR_TRY_OTHERS);
    }

    uint32_t body_size = header.body_size;
    uint32_t meta_size = header.meta_size;
    if (body_size > static_cast<uint64_t>(FLAGS_max_body_size)) {
        return MakeParseError(PARSE_ERROR_TOO_BIG_DATA);
    }

    if (meta_size > body_size) {
        return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG,
                              "FRPC metadata exceeds frame body");
    }

    if (source->size() - RpcHeader::SIZE < body_size) {
        return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
    }

    RpcMessage* message = RpcMessage::Get();
    if (message == nullptr) {
        return MakeParseError(PARSE_ERROR_NO_RESOURCE);
    }

    source->pop_front(RpcHeader::SIZE);
    source->cutn(&message->meta, meta_size);
    source->cutn(&message->payload, body_size - meta_size);
    return MakeMessage(message);
}

bool VerifyFlatBuffersRequest(const InputMessageBase* message) {
    const Server* server = static_cast<const Server*>(message->arg());
    // No credential format has been defined for FRPC. Never silently bypass
    // authentication configured for the server's other protocols.
    return server->options().auth == nullptr;
}

void ProcessFlatBuffersRequest(InputMessageBase* message_base) {
    DestroyingPtr<RpcMessage> message(
        static_cast<RpcMessage*>(message_base));
    SocketUniquePtr socket_guard(message->ReleaseSocket());
    Socket* socket = socket_guard.get();
    const Server* server = static_cast<const Server*>(message->arg());
    ScopedNonServiceError non_service_error(server);
    MetaReader reader;
    const frpc::RequestMeta* meta =
        reader.ReadFrameMeta<frpc::RequestMeta>(*message, socket, EREQUEST);
    if (meta == nullptr) {
        return;
    }
    if (!message->WaitForRead(socket)) {
        // Transport disconnect mid-READ behaves like an incomplete TCP read, not a server error.
        non_service_error.release();
        return;
    }
    const uint32_t service_id = meta->service_id();
    const uint32_t method_id = meta->method_id();
    const uint32_t message_size = meta->message_size();
    const uint32_t attachment_size = meta->attachment_size();
    auto call = std::make_unique<FlatBuffersCall>(meta->correlation_id(),
                                                  message->received_us());
    Controller* cntl = call->cntl.get();
    ControllerPrivateAccessor accessor(cntl);
    ServerPrivateAccessor server_accessor(server);
    const bool security_mode = server->options().security_mode() &&
                               socket->user() == server_accessor.acceptor();
    cntl->set_rpc_received_us(message->received_us());
    accessor.set_server(server)
        .set_security_mode(security_mode)
        .set_peer_id(socket->id())
        .set_remote_side(socket->remote_side())
        .set_local_side(socket->local_side())
        .set_auth_context(socket->auth_context())
        .set_request_protocol(PROTOCOL_FLATBUFFERS_RPC)
        .set_begin_time_us(message->received_us())
        .move_in_server_receiving_sock(socket_guard);
    if (server->thread_local_options().thread_local_data_factory != nullptr) {
        bthread_assign_data((void*)&server->thread_local_options());
    }

    do {
        if (server->options().auth != nullptr) {
            cntl->SetFailed(ERPCAUTH, "FRPC does not support authentication");
            break;
        }
        if (RejectNonBuiltinAccessFromInternalPort(cntl, *server)) {
            break;
        }
        if (!server->IsRunning()) {
            cntl->SetFailed(ELOGOFF, "Server is stopping");
            break;
        }
        if (message_size == 0 || !ValidPayloadSizes(message_size, attachment_size, *message)) {
            cntl->SetFailed(EREQUEST, "Invalid FlatBuffers request sizes");
            break;
        }
        if (message->read_allocation_error != 0) {
            message->FailReadRequest(cntl);
            break;
        }
        if (!server_accessor.AddConcurrency(cntl)) {
            cntl->SetFailed(ELIMIT, "Reached server's max_concurrency");
            break;
        }
        if (FLAGS_usercode_in_pthread && TooManyUserCode()) {
            cntl->SetFailed(ELIMIT, "Too many user code tasks");
            break;
        }
        if (method_id > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
            cntl->SetFailed(ENOMETHOD, "Invalid FlatBuffers method ID");
            break;
        }
        const Server::MethodProperty* property =
            server_accessor.FindFlatBuffersMethodPropertyByIndex(service_id, method_id);
        if (property == nullptr) {
            cntl->SetFailed(ENOMETHOD, "Unknown FlatBuffers service=%u method=%u",
                            service_id, method_id);
            break;
        }
        call->service = property->fb_service;
        call->method = property->fb_method;
        accessor.set_flatbuffers_method(property->fb_method);
        if (socket->is_overcrowded() && !server->options().ignore_eovercrowded &&
            !property->ignore_eovercrowded) {
            cntl->SetFailed(EOVERCROWDED, "FlatBuffers connection is overcrowded");
            break;
        }
        non_service_error.release();
        if (property->status != nullptr) {
            call->status = property->status;
            if (!call->status->OnRequested(nullptr, cntl)) {
                cntl->SetFailed(ELIMIT, "Reached method's max_concurrency");
                break;
            }
        }
        if (!server->AcceptRequest(cntl)) {
            break;
        }
        butil::IOBuf payload;
        message->payload.cutn(&payload, message_size);
        if (!call->request.parse_msg_from_iobuf(payload, message_size, 0)) {
            cntl->SetFailed(EREQUEST, "Fail to parse FlatBuffers request");
            break;
        }
        cntl->request_attachment().swap(message->payload);
        message.reset();
        if (FLAGS_usercode_in_pthread) {
            RunUserCode(&FlatBuffersCall::Invoke, call.release());
        } else {
            FlatBuffersCall::Invoke(call.release());
        }
        return;
    } while (false);
    call.release()->Run();
}

void ProcessFlatBuffersResponse(InputMessageBase* message_base) {
    DestroyingPtr<RpcMessage> message(
        static_cast<RpcMessage*>(message_base));
    MetaReader reader;
    const frpc::ResponseMeta* meta =
        reader.ReadFrameMeta<frpc::ResponseMeta>(*message, message->socket(), ERESPONSE);
    // Timeouts and backup requests can finish the RPC while the READ is pending.
    if (meta == nullptr || !message->WaitForRead(message->socket())) {
        return;
    }
    const int32_t error_code = meta->error_code();
    const uint32_t message_size = meta->message_size();
    const uint32_t attachment_size = meta->attachment_size();
    const bthread_id_t correlation_id = {meta->correlation_id()};
    Controller* cntl = nullptr;
    const int rc = bthread_id_lock(correlation_id, reinterpret_cast<void**>(&cntl));
    if (rc != 0) {
        return;
    }
    // A live correlation id alone does not prove that this response belongs
    // to the attempt: it must also arrive on the socket the attempt used.
    const SocketId response_socket_id =
        message->socket() != nullptr ? message->socket()->id() : INVALID_SOCKET_ID;
    if (cntl == nullptr || !ControllerPrivateAccessor(cntl)
            .does_response_match_request_socket(correlation_id, response_socket_id)) {
        LOG(WARNING) << "correlation_id=" << correlation_id.value
                     << " of the FlatBuffers response from socket "
                     << response_socket_id
                     << " does not match a request sent over it, drop it";
        CHECK_EQ(0, bthread_id_unlock(correlation_id));
        return;
    }
    ControllerPrivateAccessor accessor(cntl);
    const int saved_error = cntl->ErrorCode();
    cntl->set_rpc_received_us(message->received_us());
    do {
        if (!ValidPayloadSizes(message_size, attachment_size, *message)) {
            cntl->SetFailed(ERESPONSE, "Invalid FlatBuffers response sizes");
            break;
        }
        if (error_code != 0) {
            if (message_size != 0 || attachment_size != 0) {
                cntl->SetFailed(ERESPONSE, "FlatBuffers error response has a payload");
                break;
            }
            cntl->SetFailed(error_code, "FlatBuffers server error");
            break;
        }
        if (message_size == 0) {
            cntl->SetFailed(ERESPONSE, "Empty FlatBuffers response");
            break;
        }
        if (message->read_allocation_error != 0) {
            message->FailReadResponse(cntl);
            break;
        }
        butil::IOBuf payload;
        message->payload.cutn(&payload, message_size);
        if (cntl->response() != nullptr) {
            if (cntl->response()->GetDescriptor() != flatbuffers::Message::descriptor()) {
                cntl->SetFailed(ERESPONSE, "Response is not a FlatBuffers Message");
                break;
            }
            flatbuffers::Message response;
            if (!response.parse_msg_from_iobuf(payload, message_size, 0)) {
                cntl->SetFailed(ERESPONSE, "Fail to parse FlatBuffers response");
                break;
            }
            *static_cast<flatbuffers::Message*>(cntl->response()) = std::move(response);
        }
        cntl->response_attachment().swap(message->payload);
    } while (false);
    message.reset();
    accessor.OnResponse(correlation_id, saved_error);
}

void SerializeFlatBuffersRequest(butil::IOBuf* buf, Controller* cntl,
                                 const google::protobuf::Message* request) {
    if (request == nullptr || request->GetDescriptor() != flatbuffers::Message::descriptor()) {
        cntl->SetFailed(EREQUEST, "Request is not a FlatBuffers Message");
        return;
    }
    if (cntl->request_compress_type() != COMPRESS_TYPE_NONE ||
        cntl->request_checksum_type() != CHECKSUM_TYPE_NONE) {
        cntl->SetFailed(EREQUEST, "FRPC does not support compression or checksums");
        return;
    }
    if (!SerializePayload(*static_cast<const flatbuffers::Message*>(request), buf)) {
        cntl->SetFailed(EREQUEST, "Empty or invalid FlatBuffers request");
    }
}

void PackFlatBuffersRequest(butil::IOBuf* buf, SocketMessage**,
                            uint64_t correlation_id,
                            const google::protobuf::MethodDescriptor* method,
                            Controller* cntl, const butil::IOBuf& request,
                            const Authenticator* auth) {
    const flatbuffers::MethodDescriptor* fb_method = cntl->flatbuffers_method();
    if (method != nullptr || fb_method == nullptr || fb_method->index() < 0) {
        cntl->SetFailed(ENOMETHOD, "Use Channel::FBCallMethod with a FlatBuffers method");
        return;
    }
    if (auth != nullptr) {
        cntl->SetFailed(EREQUEST, "FRPC does not support authentication");
        return;
    }
    const size_t attachment_size = cntl->request_attachment().size();
    MetaBuilder meta;
    meta.fbb.Finish(frpc::CreateRequestMeta(
        meta.fbb, fb_method->service()->index(),
        static_cast<uint32_t>(fb_method->index()),
        static_cast<uint32_t>(request.size()),
        static_cast<uint32_t>(attachment_size), correlation_id));
    if (request.empty() ||
        !ValidSizes(request.size(), attachment_size, meta.fbb.GetSize())) {
        cntl->SetFailed(EREQUEST, "Invalid FlatBuffers request size");
        return;
    }
    if (AppendHeaderAndMeta(meta, request.size() + attachment_size, buf) != 0) {
        cntl->SetFailed(ENOMEM, "Fail to allocate FlatBuffers request header");
        return;
    }
    buf->append(request);
    buf->append(cntl->request_attachment());
}

const std::string& GetFlatBuffersMethodName(
    const google::protobuf::MethodDescriptor*, const Controller* cntl) {
    static const std::string empty;
    return cntl->flatbuffers_method() != nullptr ? cntl->flatbuffers_method()->full_name() : empty;
}

}  // namespace policy
}  // namespace brpc
#endif  // BRPC_WITH_FLATBUFFERS
