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

#ifndef BRPC_HANDSHAKE_UBSHM_HANDSHAKE_H
#define BRPC_HANDSHAKE_UBSHM_HANDSHAKE_H

#include <cstdint>
#include "brpc/handshake/handshake_adapter.h"

namespace brpc {
namespace handshake {
namespace ubshm_wire {
constexpr uint16_t HELLO_VERSION = 3;
}  // namespace ubshm_wire

// Returns the adapter used by the common transport-handshake policy parser.
// The concrete server executor is private to the implementation.
const HandshakeRegistration& GetUBShmHandshakeRegistration();

}  // namespace handshake
}  // namespace brpc

#if BRPC_WITH_UBRING
#include <string>

#include <gflags/gflags.h>

#include "butil/macros.h"
#include "brpc/transport_handshake.h"
#include "brpc/ubshm/shm/shm_def.h"
#include "brpc/ubshm/ubr_data_format.h"

namespace brpc {
namespace ubring {

DECLARE_int32(data_queue_size);
DECLARE_bool(ub_trace_verbose);

// UBSHM v3 wire payload. HandshakeSession owns framing and ACK exchange;
// this type and UBShmHandshakeAdapter only handle protocol fields.
struct HelloMessage {
    void Serialize(void* data) const;
    void Deserialize(const void* data);
    std::string toString() const;

    uint16_t msg_len;
    uint16_t hello_ver;
    uint16_t impl_ver;
    uint64_t len;
    char shm_name[SHM_MAX_NAME_BUFF_LEN];
};

UbrDataFormat PreferredDataFormatForShmType(SHM_TYPE shm_type);
UbrDataFormat SelectDataFormat(UbrDataFormat local_format,
                               uint16_t remote_format_id);

struct HelloFormatExtension {
    static const uint16_t WIRE_SIZE = 4;
    uint16_t extension_len;
    uint16_t format_id;

    void Serialize(void* data) const;
    void Deserialize(const void* data);
};

class UBShmHandshakeAdapter : public handshake::HandshakeProtocol {
public:
    explicit UBShmHandshakeAdapter(
        UbrDataFormat local_format = UBR_DATA_FORMAT_LEGACY_64)
        : _local_len(0), _server_reply(false), _remote(),
          _local_format(local_format) {}

    int ProtocolVersion() const override {
        return handshake::ubshm_wire::HELLO_VERSION;
    }
    const handshake::FrameSpec& HelloFrameSpec() const override;
    const handshake::FrameSpec& AckFrameSpec() const override;
    handshake::StepResult BuildHello(
        bool enabled, std::string* payload) override;
    handshake::StepResult ParseHello(
        const std::string& payload) override;
    bool HasExtension() const override { return true; }
    const handshake::FrameSpec& ExtensionFrameSpec() const override;
    handshake::StepResult BuildExtension(
        bool enabled, std::string* payload) override;
    handshake::StepResult ParseExtension(
        const std::string& payload) override;

    void ConfigureClientHello(uint64_t len, const char* shm_name);
    void ConfigureClientHello(const SHM& local_shm) {
        ConfigureClientHello(local_shm.len, local_shm.name);
    }
    void ConfigureServerReply(uint64_t len) {
        _local_len = len;
        _server_reply = true;
    }
    const HelloMessage& remote() const { return _remote; }
    UbrDataFormat local_format() const { return _local_format; }

    handshake::StepResult BuildHello(
        bool enabled, uint64_t len, const char* shm_name,
        std::string* payload) const;
    handshake::StepResult ParseHello(
        const std::string& payload, HelloMessage* message) const;

private:
    bool NegotiationValid(const HelloMessage& message) const;
    uint64_t _local_len;
    std::string _local_name;
    bool _server_reply;
    HelloMessage _remote;
    UbrDataFormat _local_format;
    DISALLOW_COPY_AND_ASSIGN(UBShmHandshakeAdapter);
};

}  // namespace ubring
}  // namespace brpc

#endif  // BRPC_WITH_UBRING
#endif  // BRPC_HANDSHAKE_UBSHM_HANDSHAKE_H
