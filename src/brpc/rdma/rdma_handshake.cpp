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

#if BRPC_WITH_RDMA

#include "brpc/rdma/rdma_handshake.h"
#include "brpc/rdma/rdma_handshake_constants.h"
#include "brpc/rdma/rdma_handshake_server.h"
#include "brpc/rdma/read_allocator.h"
#include "brpc/rdma/read_frame.h"

#include <string.h>
#include <algorithm>            // std::min
#include <string>
#include <limits>
#include <gflags/gflags.h>
#include "butil/iobuf.h"        // IOBuf, IOPortal, IOBufAsZeroCopy*Stream
#include "butil/sys_byteorder.h"
#include "butil/raw_pack.h"      // RawPacker, RawUnpacker
#include "brpc/socket.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/rdma_connection.h"
#include "brpc/rdma_transport.h"
#include "brpc/rdma/rdma_handshake.pb.h"
#include "butil/object_pool.h"

namespace brpc {
namespace rdma {

DEFINE_int32(rdma_client_handshake_version, 3,
             "Deprecated and ignored. Retained for command-line compatibility. "
             "Clients always start with v3 and retry v2 once if the peer rejects v3.");
DECLARE_bool(rdma_trace_verbose);

extern const uint16_t MIN_QP_SIZE;
extern const uint16_t MIN_BLOCK_SIZE;
extern uint32_t g_rdma_recv_block_size;
extern bool g_skip_rdma_init;

extern int (*IbvQueryEce)(ibv_qp*, ibv_ece*);

DEFINE_bool(rdma_ece, false, "Enable end-to-end ECE (Enhanced Connection Establishment) "
                             "negotiation in the RDMA v3 handshake. Automatically degrades "
                             "to no-ECE when the peer, the local libibverbs, or set_ece "
                             "does not support it. Acts as a kill switch (default off).");

DECLARE_bool(rdma_trace_verbose);

namespace v2_wire {

void HelloMessage::Serialize(void* data) const {
    butil::RawPacker(data)
        .pack16(msg_len)
        .pack16(hello_ver)
        .pack16(impl_ver)
        .pack32(block_size)
        .pack16(sq_size)
        .pack16(rq_size)
        .pack16(lid)
        // gid is a raw 16-byte identifier and must NOT be byte-swapped.
        .pack_bytes(gid.raw, sizeof(gid.raw))
        .pack32(qp_num);
}

void HelloMessage::Deserialize(void* data) {
    butil::RawUnpacker(data)
        .unpack16(msg_len)
        .unpack16(hello_ver)
        .unpack16(impl_ver)
        .unpack32(block_size)
        .unpack16(sq_size)
        .unpack16(rq_size)
        .unpack16(lid)
        // gid is a raw 16-byte identifier and must NOT be byte-swapped.
        .unpack_bytes(gid.raw, sizeof(gid.raw))
        .unpack32(qp_num);
}

static bool ValidHelloMessage(const HelloMessage& msg) {
    return msg.hello_ver == HELLO_V2_VERSION &&
           msg.impl_ver == IMPL_V2_VERSION &&
           msg.block_size >= MIN_BLOCK_SIZE &&
           msg.sq_size >= MIN_QP_SIZE &&
           msg.rq_size >= MIN_QP_SIZE;
}

static void TranslateV2Hello(const HelloMessage& msg, ParsedHello* out) {
    out->block_size = msg.block_size;
    out->sq_size = msg.sq_size;
    out->rq_size = msg.rq_size;
    out->lid = msg.lid;
    out->gid = msg.gid;
    out->qp_num = msg.qp_num;
}

RemoteHelloResult ReadBodyAndNegotiate(RdmaEndpoint* ep, ParsedHello* remote) {
    uint8_t data[HELLO_V2_MSG_LEN_MIN];
    if (ep->ReadFromFd(data, HELLO_V2_MSG_LEN_MIN - HELLO_MAGIC_LEN) < 0) {
        return RemoteHelloResult::ERROR;
    }
    HelloMessage remote_msg{};
    remote_msg.Deserialize(data);
    if (remote_msg.msg_len < HELLO_V2_MSG_LEN_MIN ||
        remote_msg.msg_len > HELLO_V2_MSG_LEN_MAX) {
        errno = EPROTO;
        return RemoteHelloResult::ERROR;
    }
    if (remote_msg.msg_len > HELLO_V2_MSG_LEN_MIN) {
        // Drain unknown trailing bytes so they don't pollute subsequent
        // reads (e.g. the upcoming ACK message). v2 base fields suffice for
        // private RQ negotiation. Unknown trailing bytes are optional hints.
        // SRQ changes the credit/IMM semantics and must be negotiated via v3,
        // not via extensions that a v2 peer can silently ignore.
        size_t ext_len = remote_msg.msg_len - HELLO_V2_MSG_LEN_MIN;
        if (DrainBytes(ep, ext_len) < 0) {
            return RemoteHelloResult::ERROR;
        }
    }
    if (!ValidHelloMessage(remote_msg)) {
        return RemoteHelloResult::FALLBACK;
    }
    TranslateV2Hello(remote_msg, remote);
    return RemoteHelloResult::NEGOTIATED;
}

int DrainBytes(RdmaEndpoint* ep, size_t n) {
    uint8_t scratch[64];
    while (n > 0) {
        size_t chunk = std::min(n, sizeof(scratch));
        if (ep->ReadFromFd(scratch, chunk) < 0) {
            return -1;
        }
        n -= chunk;
    }
    return 0;
}

}  // namespace v2_wire

int RdmaHandshakeClientV2::SendLocalHello() {
    RdmaEndpoint* ep = _ep;
    uint8_t data[HELLO_V2_MSG_LEN_MIN];

    RdmaLocalInfo info;
    _ep->GetLocalInfo(&info);
    v2_wire::HelloMessage local_msg{};
    local_msg.msg_len = HELLO_V2_MSG_LEN_MIN;
    local_msg.hello_ver = HELLO_V2_VERSION;
    local_msg.impl_ver = IMPL_V2_VERSION;
    local_msg.block_size = info.block_size;
    local_msg.sq_size = info.sq_size;
    local_msg.rq_size = info.rq_size;
    local_msg.lid = GetRdmaLid();
    local_msg.gid = GetRdmaGid();
    local_msg.qp_num = info.qp_num;
    fast_memcpy(data, HELLO_MAGIC, 4);
    local_msg.Serialize((char*)data + 4);
    return ep->WriteToFd(data, HELLO_V2_MSG_LEN_MIN);
}

RemoteHelloResult RdmaHandshakeClientV2::ReceiveAndParseRemoteHello(ParsedHello* remote) {
    uint8_t magic[HELLO_MAGIC_LEN];
    if (_ep->ReadFromFd(magic, HELLO_MAGIC_LEN) < 0) {
        return RemoteHelloResult::ERROR;
    }
    if (memcmp(magic, HELLO_MAGIC, HELLO_MAGIC_LEN) != 0) {
        errno = EPROTO;
        return RemoteHelloResult::ERROR;
    }

    return v2_wire::ReadBodyAndNegotiate(_ep, remote);
}

// Parse one complete v2 client hello out of `_source` (non-blocking).
// v2 hello: [ "RDMA" 4B ][ msg_len 2B ][ 34B ... ], base total = 40B.
RemoteHelloResult RdmaHandshakeServerV2::ReceiveAndParseRemoteHello(ParsedHello* remote) {
    butil::IOBuf* source = _source;
    constexpr size_t HDR_LEN = HELLO_MAGIC_LEN + 2;
    if (source->size() < HDR_LEN) {
        // msg_len has not fully arrived yet.
        return RemoteHelloResult::NEED_MORE;
    }

    uint8_t hdr[HDR_LEN];
    CHECK_EQ(source->copy_to(hdr, sizeof(hdr)), sizeof(hdr));

    uint16_t msg_len = 0;
    butil::RawUnpacker(hdr + HELLO_MAGIC_LEN).unpack16(msg_len);
    if (msg_len < HELLO_V2_MSG_LEN_MIN || msg_len > HELLO_V2_MSG_LEN_MAX) {
        errno = EPROTO;
        return RemoteHelloResult::ERROR;
    }
    if (source->size() < msg_len) {
        // Full message has not fully arrived yet.
        return RemoteHelloResult::NEED_MORE;
    }

    // Consume the whole hello: magic + 36B base body + optional extension.
    CHECK_EQ(source->pop_front(HELLO_MAGIC_LEN), HELLO_MAGIC_LEN);
    uint8_t body[HELLO_V2_MSG_LEN_MIN - HELLO_MAGIC_LEN];  // 36B
    CHECK_EQ(source->cutn(body, sizeof(body)), sizeof(body));
    if (!source->empty()) {
        // Drain unknown trailing bytes.
        source->clear();
    }

    v2_wire::HelloMessage remote_msg{};
    remote_msg.Deserialize(body);
    if (!v2_wire::ValidHelloMessage(remote_msg)) {
        return RemoteHelloResult::FALLBACK;
    }
    v2_wire::TranslateV2Hello(remote_msg, remote);
    return RemoteHelloResult::NEGOTIATED;
}

int RdmaHandshakeServerV2::SendLocalHello() {
    uint8_t data[HELLO_V2_MSG_LEN_MIN];
    RdmaLocalInfo info;
    _ep->GetLocalInfo(&info);
    v2_wire::HelloMessage local_msg{};
    local_msg.msg_len = HELLO_V2_MSG_LEN_MIN;
    auto rdma_transport = static_cast<RdmaTransport*>(_ep->_socket->_transport.get());
    if (rdma_transport->_rdma_state == RdmaTransport::RDMA_OFF) {
        local_msg.hello_ver = 0;
        local_msg.impl_ver = 0;
        local_msg.block_size = 0;
        local_msg.sq_size = 0;
        local_msg.rq_size = 0;
        local_msg.lid = 0;
        memset(local_msg.gid.raw, 0, sizeof(local_msg.gid.raw));
        local_msg.qp_num     = 0;
    } else {
        local_msg.hello_ver = HELLO_V2_VERSION;
        local_msg.impl_ver = IMPL_V2_VERSION;
        local_msg.block_size = info.block_size;
        local_msg.sq_size = info.sq_size;
        local_msg.rq_size = info.rq_size;
        local_msg.lid = GetRdmaLid();
        local_msg.gid = GetRdmaGid();
        local_msg.qp_num = info.qp_num;
    }
    fast_memcpy(data, HELLO_MAGIC, 4);
    local_msg.Serialize((char*)data + 4);
    return _ep->WriteToFd(data, HELLO_V2_MSG_LEN_MIN);
}

namespace v3_wire {

static bool ValidHelloParameters(const RdmaHello& msg) {
    if (msg.gid().size() != sizeof(ibv_gid)) {
        return false;
    }
    // ParsedHello stores these as uint16_t. Reject values that would truncate.
    constexpr uint16_t MAX_UINT16 = std::numeric_limits<uint16_t>::max();
    if (msg.sq_size() > MAX_UINT16 || msg.rq_size() > MAX_UINT16 || msg.lid() > MAX_UINT16) {
        return false;
    }
    if (msg.block_size() < MIN_BLOCK_SIZE) {
        return false;
    }
    if (msg.sq_size() < MIN_QP_SIZE) {
        return false;
    }
    if (msg.srq_protocol() == 1) {
        if (msg.rq_size() != 0 || msg.fc_window() < 4 ||
            msg.fc_window() > MAX_UINT16) {
            return false;
        }
    } else if (msg.srq_protocol() != 0 || msg.has_fc_window() ||
               msg.rq_size() < MIN_QP_SIZE) {
        return false;
    }
    // Validate MTU: must be a valid ibv_mtu enum value (IBV_MTU_256..IBV_MTU_4096)
    // to prevent invalid values from being passed to ibv_modify_qp.
    if (msg.has_mtu() &&
        (msg.mtu() < IBV_MTU_256 || msg.mtu() > IBV_MTU_4096)) {
        return false;
    }
    return true;
}

bool ValidRdmaHello(const RdmaHello& msg) {
    return (msg.qp_num() != 0 || g_skip_rdma_init) && ValidHelloParameters(msg);
}

bool IsLegacyDeclinedHello(const RdmaHello& msg) {
    if (msg.qp_num() != 0 || msg.has_ece() || msg.has_mtu() ||
        msg.has_srq_protocol() || msg.has_fc_window() || msg.has_read_frame_version() ||
        msg.has_responder_read_depth() || msg.has_read_min_size() || msg.has_max_read_segments() ||
        msg.has_read_max_size()) {
        return false;
    }
    // Early v3 servers sent their private RQ parameters even when they had
    // declined the hello before allocating a QP.
    if (ValidHelloParameters(msg)) {
        return true;
    }
    // A legacy all-zero reply asks the client to send ACK=0 and use TCP on
    // this connection. Both TCP-only servers and RDMA servers declining the
    // current handshake sent it, so support for a private RQ is unknown.
    // A client that offered SRQ may choose to try a private RQ on a new connection.
    ibv_gid zero_gid{};
    return msg.block_size() == 0 && msg.sq_size() == 0 && msg.rq_size() == 0 &&
           msg.lid() == 0 && msg.gid().size() == sizeof(zero_gid) &&
           memcmp(msg.gid().data(), zero_gid.raw, sizeof(zero_gid)) == 0;
}

int FillLocalRdmaHello(const RdmaEndpoint* ep, RdmaHello* msg) {
    RdmaLocalInfo info;
    ep->GetLocalInfo(&info);
    msg->set_block_size(info.block_size);
    msg->set_sq_size(info.sq_size);
    msg->set_rq_size(info.rq_size);
    if (info.srq_protocol != 0) {
        msg->set_srq_protocol(info.srq_protocol);
        msg->set_fc_window(info.fc_window);
    } else if (info.read_depth != 0) {
        // Nonzero before Activate() on a READ-capable client, and after Activate()
        // on a server only when both peers negotiated READ on this dedicated QP.
        ReceiveAllocatorConfig config;
        int rc = GetReceiveAllocator(&config);
        if (rc != 0) {
            errno = rc;
            return -1;
        }

        msg->set_read_frame_version(RDMA_READ_FRAME_VERSION);
        msg->set_responder_read_depth(GetRdmaReadCapabilities().responder_depth);
        msg->set_read_min_size(FLAGS_rdma_read_min_size);
        msg->set_read_max_size(config.max_bytes);
        msg->set_max_read_segments(info.max_read_segments);
    }
    msg->set_lid(GetRdmaLid());
    ibv_gid gid = GetRdmaGid();
    msg->set_gid(reinterpret_cast<const char*>(gid.raw), sizeof(gid.raw));
    msg->set_qp_num(info.qp_num);

    // Advertise ECE when enabled and _outgoing_ece is populated (locally
    // queried capabilities on the client; reduced/negotiated ECE after RTS
    // on the server). Omit the field otherwise so the peer degrades to no-ECE.
    if (FLAGS_rdma_ece && ep->_outgoing_ece.has_value()) {
        RdmaEce* ece = msg->mutable_ece();
        ece->set_vendor_id(ep->_outgoing_ece->vendor_id);
        ece->set_options(ep->_outgoing_ece->options);
        ece->set_comp_mask(ep->_outgoing_ece->comp_mask);
    }

    // Advertise MTU if the endpoint has a value to advertise.
    // Client side: queried local active MTU (filled before C_HELLO_SEND).
    // Server side: negotiated MTU = min(local_mtu, client_mtu)
    //   (filled in BringUpQp).
    // nullopt -> omit the field (peer falls back to IBV_MTU_1024).
    if (ep->_outgoing_mtu.has_value()) {
        msg->set_mtu(*ep->_outgoing_mtu);
    }
    return 0;
}

int ReadAndParseV3Hello(RdmaEndpoint* ep, RdmaHello* out) {
    uint8_t size_buf[HELLO_V3_PB_SIZE_LEN];
    if (ep->ReadFromFd(size_buf, HELLO_V3_PB_SIZE_LEN) < 0) {
        return -1;
    }
    uint32_t pb_size = butil::NetToHost32(
        *reinterpret_cast<const uint32_t*>(size_buf));
    if (pb_size == 0 || pb_size > HELLO_V3_MAX_PB_SIZE) {
        errno = EPROTO;
        return -1;
    }
    butil::IOPortal body;
    if (ep->ReadFromFd(&body, pb_size) < 0) {
        return -1;
    }

    butil::IOBufAsZeroCopyInputStream input(body);
    if (!out->ParseFromZeroCopyStream(&input)) {
        LOG(ERROR) << "Failed to parse RdmaHello";
        errno = EPROTO;
        return -1;
    }
    return 0;
}

int WriteV3Hello(RdmaEndpoint* ep, const RdmaHello& msg) {
    uint32_t pb_size = static_cast<uint32_t>(msg.ByteSizeLong());
    if (pb_size > HELLO_V3_MAX_PB_SIZE) {
        errno = EPROTO;
        return -1;
    }

    // [ "RDM3" 4B ][ pb_size 4B (big-endian) ][ RdmaHello protobuf bytes ]
    butil::IOBuf packet;
    packet.append(HELLO_MAGIC_V3, HELLO_MAGIC_LEN);
    uint32_t pb_size_be = butil::HostToNet32(pb_size);
    packet.append(&pb_size_be, HELLO_V3_PB_SIZE_LEN);
    butil::IOBufAsZeroCopyOutputStream output(&packet);
    if (!msg.SerializeToZeroCopyStream(&output)) {
        LOG(ERROR) << "Failed to serialize RdmaHello";
        errno = EPROTO;
        return -1;
    }
    return ep->WriteToFd(&packet);
}

void TranslateHello(const RdmaHello& msg, ParsedHello* out) {
    out->srq_protocol = msg.srq_protocol();
    out->fc_window = msg.fc_window();
    if (msg.srq_protocol() == 0 &&
        msg.read_frame_version() == RDMA_READ_FRAME_VERSION &&
        msg.responder_read_depth() > 0 && msg.responder_read_depth() <= UINT8_MAX &&
        msg.read_min_size() > 0 && msg.max_read_segments() > 0) {
        out->read_depth = msg.responder_read_depth();
        out->read_min_size = msg.read_min_size();
        out->read_max_size = msg.read_max_size();
        out->max_read_segments = msg.max_read_segments();
    }
    out->block_size = msg.block_size();
    out->sq_size = static_cast<uint16_t>(msg.sq_size());
    out->rq_size = static_cast<uint16_t>(msg.rq_size());
    out->lid = static_cast<uint16_t>(msg.lid());
    fast_memcpy(out->gid.raw, msg.gid().data(), sizeof(out->gid.raw));
    out->qp_num = msg.qp_num();
    if (FLAGS_rdma_ece && msg.has_ece()) {
        ibv_ece ece;
        ece.vendor_id = msg.ece().vendor_id();
        ece.options   = msg.ece().options();
        ece.comp_mask = msg.ece().comp_mask();
        out->ece = ece;
    }
    if (msg.has_mtu()) {
        out->path_mtu = msg.mtu();
    }
}

}  // namespace v3_wire

int RdmaHandshakeClientV3::SendLocalHello() {
    // Query local ECE capabilities so they can be advertised in the client
    // hello. v3-only. Best-effort: any failure or missing API just means we
    // won't advertise ECE (the peer then degrades to no-ECE establishment).
    if (FLAGS_rdma_ece && _ep->_connection != nullptr) {
        ibv_ece ece;
        if (_ep->_connection->QueryEce(&ece) == 0) {
            _ep->_outgoing_ece = ece;
        } else {
            LOG_IF(WARNING, FLAGS_rdma_trace_verbose)
                << "Fail to IbvQueryEce on client, ECE not advertised: "
                << _ep->_socket->description();
        }
    }

    // Query local active MTU so it can be advertised in the client hello.
    // Best-effort: any failure just means we won't advertise MTU
    // (the peer falls back to IBV_MTU_1024).
    // In UT mode (g_skip_rdma_init=true), GetRdmaActiveMtu() returns the
    // default IBV_MTU_1024 (g_active_mtu is never overwritten by OpenDevice),
    // so the client hello still includes a valid MTU.
    _ep->_outgoing_mtu = GetRdmaActiveMtu();

    RdmaHello local_msg{};
    if (v3_wire::FillLocalRdmaHello(_ep, &local_msg) != 0) {
        return -1;
    }
    return v3_wire::WriteV3Hello(_ep, local_msg);
}

RemoteHelloResult RdmaHandshakeClientV3::ReceiveAndParseRemoteHello(ParsedHello* remote) {
    uint8_t magic[HELLO_MAGIC_LEN];
    if (_ep->ReadFromFd(magic, HELLO_MAGIC_LEN) < 0) {
        if (errno == EEOF || errno == ECONNRESET) {
            return RemoteHelloResult::RETRY_V2;
        }
        return RemoteHelloResult::ERROR;
    }
    if (memcmp(magic, HELLO_MAGIC_V3, HELLO_MAGIC_LEN) != 0) {
        errno = EPROTO;
        if (memcmp(magic, HELLO_MAGIC, HELLO_MAGIC_LEN) == 0) {
            return RemoteHelloResult::RETRY_V2;
        }
        return RemoteHelloResult::ERROR;
    }

    RdmaHello remote_msg{};
    if (v3_wire::ReadAndParseV3Hello(_ep, &remote_msg) < 0) {
        return RemoteHelloResult::ERROR;
    }
    if (remote_msg.declined()) {
        return RemoteHelloResult::DECLINED;
    }
    if (!v3_wire::ValidRdmaHello(remote_msg)) {
        return v3_wire::IsLegacyDeclinedHello(remote_msg) ? RemoteHelloResult::DECLINED
                                                          : RemoteHelloResult::FALLBACK;
    }
    v3_wire::TranslateHello(remote_msg, remote);
    return RemoteHelloResult::NEGOTIATED;
}

// Parse one complete v3 client hello out of `_source` (non-blocking).
// v3 hello: [ "RDM3" 4B ][ pb_size 4B (big-endian) ][ RdmaHello ]
RemoteHelloResult RdmaHandshakeServerV3::ReceiveAndParseRemoteHello(ParsedHello* remote) {
    constexpr size_t HDR_LEN = HELLO_MAGIC_LEN + HELLO_V3_PB_SIZE_LEN;
    if (_source->size() < HDR_LEN) {
        // pb_size has not fully arrived yet.
        return RemoteHelloResult::NEED_MORE;
    }

    uint8_t hdr[HDR_LEN];
    CHECK_EQ(_source->copy_to(hdr, sizeof(hdr)), sizeof(hdr));

    uint32_t pb_size = butil::NetToHost32(
        *reinterpret_cast<const uint32_t*>(hdr + HELLO_MAGIC_LEN));
    if (pb_size == 0 || pb_size > HELLO_V3_MAX_PB_SIZE) {
        errno = EPROTO;
        return RemoteHelloResult::ERROR;
    }
    size_t total = HDR_LEN + pb_size;
    if (_source->size() < total) {
        // Full message has not fully arrived yet.
        return RemoteHelloResult::NEED_MORE;
    }

    CHECK_EQ(_source->cutn(hdr, HDR_LEN), HDR_LEN);
    butil::IOBuf pb;
    CHECK_EQ(_source->cutn(&pb, pb_size), pb_size);
    RdmaHello remote_msg;
    butil::IOBufAsZeroCopyInputStream input(pb);
    if (!remote_msg.ParseFromZeroCopyStream(&input)) {
        LOG(ERROR) << "Failed to parse RdmaHello";
        errno = EPROTO;
        return RemoteHelloResult::ERROR;
    }
    if (!v3_wire::ValidRdmaHello(remote_msg)) {
        return RemoteHelloResult::FALLBACK;
    }
    v3_wire::TranslateHello(remote_msg, remote);
    return RemoteHelloResult::NEGOTIATED;
}

int RdmaHandshakeServerV3::SendLocalHello() {
    RdmaHello local_msg{};
    auto rdma_transport = static_cast<RdmaTransport*>(_ep->_socket->_transport.get());
    if (rdma_transport->_rdma_state == RdmaTransport::RDMA_OFF) {
        FillDeclinedV3Hello(&local_msg);
    } else if (v3_wire::FillLocalRdmaHello(_ep, &local_msg) != 0) {
        return -1;
    }
    return v3_wire::WriteV3Hello(_ep, local_msg);
}

std::unique_ptr<RdmaHandshake> CreateServerHandshakeByMagic(
    RdmaEndpoint* ep, butil::IOBuf* source, const uint8_t magic[HELLO_MAGIC_LEN]) {
    if (memcmp(magic, HELLO_MAGIC, HELLO_MAGIC_LEN) == 0) {
        return std::make_unique<RdmaHandshakeServerV2>(ep, source);
    }
    if (memcmp(magic, HELLO_MAGIC_V3, HELLO_MAGIC_LEN) == 0) {
        return std::make_unique<RdmaHandshakeServerV3>(ep, source);
    }
    return nullptr;
}

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
