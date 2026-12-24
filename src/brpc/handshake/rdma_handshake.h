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

#ifndef BRPC_HANDSHAKE_RDMA_HANDSHAKE_H
#define BRPC_HANDSHAKE_RDMA_HANDSHAKE_H

#include "brpc/handshake/handshake_adapter.h"

namespace brpc {
namespace handshake {

const HandshakeRegistration& GetRdmaHandshakeRegistration();

}  // namespace handshake
}  // namespace brpc

#if BRPC_WITH_RDMA

#include <memory>
#include <string>
#include <vector>

#include <infiniband/verbs.h>

#include "butil/containers/optional.h"
#include "butil/macros.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/handshake/rdma_handshake_constants.h"
#include "brpc/transport_handshake.h"

namespace brpc {
namespace rdma {

namespace v2_wire {

struct HelloMessage {
    void Serialize(void* data) const;
    void Deserialize(const void* data);

    uint16_t msg_len;
    uint16_t hello_ver;
    uint16_t impl_ver;
    uint32_t block_size;
    uint16_t sq_size;
    uint16_t rq_size;
    uint16_t lid;
    ibv_gid gid;
    uint32_t qp_num;
};

}  // namespace v2_wire

// RDMA adapters implement only protocol fields. HandshakeSession owns frame
// I/O, length validation, ACK exchange and resource callback ordering.
class RdmaHandshakeProtocol : public handshake::HandshakeProtocol {
public:
    RdmaHandshakeProtocol(RdmaEndpoint* ep, int version, bool client)
        : _ep(ep), _version(version), _client(client), _remote() {}
    handshake::StepResult BuildHello(bool enabled, std::string* payload) override;

    int ProtocolVersion() const override { return _version; }
    const handshake::FrameSpec& AckFrameSpec() const override;
    handshake::StepResult ParseHello(
        const std::string& payload) override;
    const ParsedHello& remote() const { return _remote; }
    bool peer_declined() const { return _peer_declined; }

    const handshake::FrameSpec& HelloFrameSpec() const override {
        return RdmaHelloFrameSpec(_version);
    }

protected:
    void FillLocalHello(ParsedHello* local) const;
    void PrepareClientEce();

    RdmaEndpoint* _ep;
    int _version;
    bool _client;
    ParsedHello _remote;

private:
    bool _peer_declined = false;
    DISALLOW_COPY_AND_ASSIGN(RdmaHandshakeProtocol);
};

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
#endif  // BRPC_HANDSHAKE_RDMA_HANDSHAKE_H
