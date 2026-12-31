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

#include "brpc/handshake/urma_handshake.h"

#include "butil/logging.h"
#include "brpc/urma/urma_handshake.pb.h"

namespace brpc {
namespace urma {
bool DecodeV3Hello(const std::string& payload, UrmaHello* hello) {
    return hello->ParseFromString(payload) && hello->eid().size() == 16 &&
           hello->seg_eid().size() == 16;
}
}  // namespace urma

namespace handshake {

const FrameSpec& UrmaHelloFrameSpec(int version) {
    static const FrameSpec v2 = [] {
        FrameSpec spec("URMA", 4, 86, 4096, FrameSpec::U16_TOTAL_LENGTH);
        spec.ack_on_decline = false;
        return spec;
    }();
    static const FrameSpec v3 = [] {
        FrameSpec spec("URM3", 4, 8, 4104, FrameSpec::U32_BODY_LENGTH);
        spec.ack_on_decline = false;
        return spec;
    }();
    return version == 3 ? v3 : v2;
}

FrameResult UrmaFallbackAdapter::ParseDeclinedHello(
        butil::IOBuf* source, const FrameSpec& spec) const {
    if (&spec != &UrmaHelloFrameSpec(3)) {
        return HandshakeAdapter::ParseDeclinedHello(source, spec);
    }
    std::string payload;
    const auto result = FrameCodec::ParseBufferedFrame(source, spec, &payload);
    urma::UrmaHello hello;
    return result == FRAME_OK && !urma::DecodeV3Hello(payload, &hello)
        ? FRAME_PROTOCOL_ERROR : result;
}

const std::string& UrmaFallbackAdapter::DeclinedHello(const FrameSpec& spec) const {
    static const std::string v2 = [] {
        std::string frame;
        CHECK_EQ(FRAME_OK, FrameCodec::Encode(UrmaHelloFrameSpec(2),
                                              std::string(80, '\0'), &frame));
        return frame;
    }();
    static const std::string v3 = [] {
        urma::UrmaHello hello;
        hello.set_buffer_size(0);
        hello.set_recv_buffer_cnt(0);
        hello.set_jetty_id(0);
        hello.set_eid(std::string(16, '\0'));
        hello.set_uasid(0);
        hello.set_tp_type(0);
        hello.set_seg_eid(std::string(16, '\0'));
        hello.set_seg_uasid(0);
        hello.set_seg_va(0);
        hello.set_seg_len(0);
        hello.set_seg_token_id(0);
        std::string frame;
        CHECK_EQ(FRAME_OK, FrameCodec::Encode(UrmaHelloFrameSpec(3),
                                              hello.SerializeAsString(), &frame));
        return frame;
    }();
    return &spec == &UrmaHelloFrameSpec(3) ? v3 : v2;
}

#if !BRPC_WITH_URMA
const HandshakeRegistration& GetUrmaHandshakeRegistration() {
    static UrmaFallbackAdapter server;
    static const HandshakeRegistration registration = {
        SOCKET_MODE_URMA, &server, {&UrmaHelloFrameSpec(2), &UrmaHelloFrameSpec(3)},
        nullptr, nullptr, nullptr, nullptr, nullptr,
    };
    return registration;
}
#endif

}  // namespace handshake
}  // namespace brpc
