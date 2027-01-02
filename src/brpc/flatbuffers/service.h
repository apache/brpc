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

#ifndef BRPC_FLATBUFFERS_SERVICE_H
#define BRPC_FLATBUFFERS_SERVICE_H

#include "butil/config.h"
#include "butil/macros.h"

#if BRPC_WITH_FLATBUFFERS
#if __cplusplus < 201703L
#error "bRPC FlatBuffers support requires C++17 or later"
#endif
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace google {
namespace protobuf {
class Closure;
class RpcController;
}  // namespace protobuf
}  // namespace google

namespace brpc {
class Channel;

namespace flatbuffers {
class Message;
class ServiceDescriptor;

struct BrpcDescriptorTable {
    // A namespace, optionally followed by one period. Empty means global scope.
    std::string prefix;
    std::string service_name;
    // Whitespace-separated method names in declaration order.
    std::string method_name_list;
    // Stable wire IDs, NOT array positions. Empty retains legacy ordinal IDs.
    // New schemas should specify every ID; IDs must be nonnegative and unique.
    std::vector<int> method_ids;
    // Maximum schema alignments in declaration order. Either vector may be
    // omitted to use kBufferAlignment for that direction.
    std::vector<uint8_t> request_alignments = {};
    std::vector<uint8_t> response_alignments = {};
};

class MethodDescriptor {
public:
    MethodDescriptor(const std::string& name, const ServiceDescriptor* service,
                     int index);
    const std::string& name() const { return _name; }
    const std::string& full_name() const { return _full_name; }
    int index() const { return _index; }
    const ServiceDescriptor* service() const { return _service; }
    size_t request_alignment() const { return _request_alignment; }
    size_t response_alignment() const { return _response_alignment; }

private:
    friend class ServiceDescriptor;
    MethodDescriptor(const std::string& name, const ServiceDescriptor* service,
                     int index, uint8_t request_alignment,
                     uint8_t response_alignment);

    std::string _name;
    std::string _full_name;
    const ServiceDescriptor* _service;
    int _index;
    uint8_t _request_alignment;
    uint8_t _response_alignment;
};

// Immutable after successful initialization. Owns all method descriptors.
class ServiceDescriptor {
public:
    ServiceDescriptor() : _index(0) {}
    int init(const BrpcDescriptorTable& table);
    const std::string& name() const { return _name; }
    const std::string& full_name() const { return _full_name; }
    // MurmurHash3 of the canonical fully-qualified service name, seed 1.
    uint32_t index() const { return _index; }
    int method_count() const { return static_cast<int>(_methods.size()); }
    // Dense declaration-order lookup, for enumeration and generated stubs.
    const MethodDescriptor* method(int position) const;
    // Sparse stable-ID lookup, for wire dispatch. The fb_rpc transport uses
    // this method to resolve stable wire IDs; missing IDs return nullptr.
    const MethodDescriptor* FindMethodByIndex(int id) const;

private:
    DISALLOW_COPY_AND_ASSIGN(ServiceDescriptor);
    std::string _name;
    std::string _full_name;
    uint32_t _index;
    std::vector<std::unique_ptr<MethodDescriptor> > _methods;
};

// On success the caller owns *out; on failure *out is unchanged.
int parse_service_descriptors(const BrpcDescriptorTable& table,
                              ServiceDescriptor** out);

class RpcChannel {
public:
    RpcChannel() = default;
    virtual ~RpcChannel() = default;
    virtual void FBCallMethod(const MethodDescriptor* method,
                              google::protobuf::RpcController* controller,
                              const Message* request, Message* response,
                              google::protobuf::Closure* done) = 0;

private:
    DISALLOW_COPY_AND_ASSIGN(RpcChannel);
};

// Returns an RpcChannel that issues fb_rpc calls through `channel', or nullptr
// when `channel' is nullptr. Generated stubs use it so that brpc::Channel does
// not have to inherit RpcChannel, which keeps its layout independent of
// BRPC_WITH_FLATBUFFERS. The adapter deletes `channel' when `owns_channel'.
RpcChannel* NewChannelAdapter(::brpc::Channel* channel, bool owns_channel);

class Service {
public:
    Service() = default;
    virtual ~Service() = default;
    enum ChannelOwnership { STUB_OWNS_CHANNEL, STUB_DOESNT_OWN_CHANNEL };
    virtual const ServiceDescriptor* GetDescriptor() = 0;
    // Public dispatch contract consumed by generated services and fb_rpc:
    // generated dispatch validates the method and request schema, reports
    // failures through controller, and runs a non-null done exactly once.
    // Successful implementations may complete asynchronously; request,
    // response and controller must remain alive until done is run.
    virtual void FBCallMethod(const MethodDescriptor* method,
                              google::protobuf::RpcController* controller,
                              const Message* request, Message* response,
                              google::protobuf::Closure* done) = 0;

private:
    DISALLOW_COPY_AND_ASSIGN(Service);
};

}  // namespace flatbuffers
}  // namespace brpc
#endif  // BRPC_WITH_FLATBUFFERS
#endif  // BRPC_FLATBUFFERS_SERVICE_H
