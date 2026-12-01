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

#ifndef BRPC_RDMA_TRANSPORT_H
#define BRPC_RDMA_TRANSPORT_H

#if BRPC_WITH_RDMA
#include "brpc/socket.h"
#include "brpc/channel.h"
#include "brpc/transport.h"

namespace brpc {
// Test-only injection point in rdma_transport.cpp: when true, DoInit() acts
// as if the RdmaEndpoint allocation failed (see rdma_transport.cpp).
extern bool g_rdma_ep_alloc_fail;

class RdmaTransport : public Transport {
friend class TransportFactory;
friend class rdma::RdmaEndpoint;
friend class rdma::RdmaConnect;
friend class rdma::RdmaHandshakeServerV2;
friend class rdma::RdmaHandshakeServerV3;
public:
    void DoInit(Socket* socket, const SocketOptions& options, bool use_gdr);
    void Init(Socket* socket, const SocketOptions& options) override;
    void Release() override;
    int Reset(int32_t expected_nref) override;
    std::shared_ptr<AppConnect> Connect() override;
    int CutFromIOBuf(butil::IOBuf* buf) override;
    ssize_t CutFromIOBufList(butil::IOBuf** buf, size_t ndata) override;
#if BRPC_WITH_GDR
    // GDR send path: `gpu' is parallel to `buf' and carries the device bytes
    // (the device attachment) of each message; null entries mean no device
    // bytes for that message. Delegates to the endpoint's shared
    // CutFromIOBufList (which appends the device blocks after the host bytes
    // of the same message). Fails with ENOSYS unless the connection is a
    // negotiated GDR connection.
    ssize_t CutFromIOBufList(butil::IOBuf** buf, size_t ndata,
                             butil::GpuBuf** gpu) override;
#endif  // BRPC_WITH_GDR
    int WaitEpollOut(butil::atomic<int>* _epollout_butex, bool pollin, const timespec duetime) override;
    void ProcessEvent(bthread_attr_t attr) override;
    void QueueMessage(InputMessageClosure& inputMsg, int* num_bthread_created, bool last_msg) override;
    void Debug(std::ostream &os) override;
    rdma::RdmaEndpoint* GetRdmaEp() {
        CHECK(_rdma_ep != nullptr);
        return _rdma_ep;
    }
#if BRPC_WITH_GDR
    // The RDMA endpoint of this socket, or null when it was never created
    // (e.g. RdmaEndpoint allocation failed and the socket fell back to TCP).
    // Unlike GetRdmaEp() this treats a missing endpoint as a normal state, so
    // it is safe on the data path where the TCP fallback is expected.
    rdma::RdmaEndpoint* RdmaEpOrNull() const { return _rdma_ep; }

    // True when the RDMA handshake has negotiated RDMA on this connection
    // (RDMA_ON) and an endpoint exists. Device bytes (GDR) can only be sent
    // in this state: before the handshake finishes (RDMA_UNKNOWN) or after a
    // fallback (RDMA_OFF) the data path goes over TCP and cannot carry them.
    bool RdmaNegotiated() const {
        return _rdma_ep != nullptr && _rdma_state == RDMA_ON;
    }
#endif  // BRPC_WITH_GDR
    static int ContextInitOrDie(bool serverOrNot, const void* _options);
private:
    static bool OptionsAvailableForRdma(const ChannelOptions* opt);
    static bool OptionsAvailableOverRdma(const ServerOptions* opt);

    // The on/off state of RDMA
    enum RdmaState {
        RDMA_ON,
        RDMA_OFF,
        RDMA_UNKNOWN
    };
    // The RdmaEndpoint
    rdma::RdmaEndpoint* _rdma_ep = nullptr;
    // Should use RDMA or not
    RdmaState _rdma_state;
    std::shared_ptr<TcpTransport>  _tcp_transport;
};
} // namespace brpc
#endif // BRPC_WITH_RDMA
#endif //BRPC_RDMA_TRANSPORT_H
