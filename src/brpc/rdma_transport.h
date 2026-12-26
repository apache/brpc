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
namespace rdma {
struct ReadInputBatch;
}

class RdmaTransport : public Transport {
friend class TransportFactory;
friend class rdma::RdmaEndpoint;
friend class rdma::RdmaConnect;
friend class rdma::RdmaHandshakeServerV2;
friend class rdma::RdmaHandshakeServerV3;
public:
    void Init(Socket* socket, const SocketOptions& options) override;
    void Release() override;
    int SetupWrite(size_t read_bulk_size, butil::IOBuf* data) override;
    int Reset(int32_t expected_nref) override;
    std::shared_ptr<AppConnect> Connect() override;
    int CutFromIOBuf(butil::IOBuf* buf) override;
    ssize_t CutFromIOBufList(butil::IOBuf** buf, size_t ndata) override;
    int WaitEpollOut(butil::atomic<int>* _epollout_butex, bool pollin, const timespec duetime) override;
    void ProcessEvent(bthread_attr_t attr) override;
    void QueueMessage(InputMessageClosure& input_msg, bool last_msg,
                      int* num_bthread_created) override;
    // Transfers ownership to a worker on success. The caller still owns msg
    // when inline processing is configured or a worker cannot be started.
    static bool TryQueueMessage(InputMessageBase* msg, bthread_attrflags_t flags);
    void Debug(std::ostream &os) override;
    rdma::RdmaEndpoint* GetRdmaEp() {
        CHECK(_rdma_ep != nullptr);
        return _rdma_ep;
    }
    static int ContextInitOrDie(bool serverOrNot, const void* _options);
private:
    // Handler slot >= 0 in InputMessenger, or a negated errno (< 0) when the
    // protocol is unregistered (-EPROTO) or incompatible (-EPROTONOSUPPORT).
    // `handles_deferred_read' is true for built-in process callbacks that call
    // RpcMessage::WaitForRead() themselves and handle `read_allocation_error'.
    struct ReadHandler {
        int index{-EPROTO};
        bool handles_deferred_read{false};
    };
    void EnsureReadHandlersResolved();
    int ProcessRdmaMessages(InputMessengerProcessor& processor, uint64_t received_us,
                            uint64_t base_realtime, rdma::ReadInputBatch* input,
                            InputMessageClosure* last_msg);
    int ProcessRdmaParts(InputMessengerProcessor& processor, rdma::ReadInputBatch* input,
                         InputMessengerProcessor::MessageBatch* batch);

    static bool OptionsAvailableForRdma(const ChannelOptions* opt);
    static bool OptionsAvailableOverRdma(const ServerOptions* opt);

    // The on/off state of RDMA
    enum RdmaState {
        RDMA_ON,
        RDMA_OFF,
        RDMA_UNKNOWN
    };
    // The RdmaEndpoint
    rdma::RdmaEndpoint* _rdma_ep{nullptr};
    // Should use RDMA or not
    RdmaState _rdma_state;
    std::shared_ptr<TcpTransport>  _tcp_transport;
    ReadHandler _prpc_read_handler;
    ReadHandler _frpc_read_handler;
    bool _read_handlers_resolved{false};
};
} // namespace brpc
#endif // BRPC_WITH_RDMA
#endif //BRPC_RDMA_TRANSPORT_H
