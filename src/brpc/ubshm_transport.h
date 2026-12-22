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

#ifndef BRPC_UB_TRANSPORT_H
#define BRPC_UB_TRANSPORT_H
#if BRPC_WITH_UBRING
#include "brpc/socket.h"
#include "brpc/channel.h"
#include "brpc/transport.h"
#include "brpc/ubshm/shm/shm_def.h"
#include "brpc/ubshm/ubr_data_format.h"

namespace brpc {
namespace handshake {
struct HandshakeRegistration;
}
class UBShmTransport : public Transport {
friend class TransportFactory;
friend struct handshake::HandshakeRegistration;
friend class ubring::UBShmEndpoint;
public:
    void Init(Socket* socket, const SocketOptions& options) override;
    void Release() override;
    int Reset(int32_t expected_nref) override;
    std::shared_ptr<AppConnect> Connect() override;
    int CutFromIOBuf(butil::IOBuf* buf) override;
    ssize_t CutFromIOBufList(butil::IOBuf** buf, size_t ndata) override;
    int WaitEpollOut(butil::atomic<int>* epollout_butex,
                     bool pollin, timespec duetime) override;
    void ProcessEvent(bthread_attr_t attr) override;
    void QueueMessage(InputMessageClosure& input_msg, bool last_msg,
                      int* num_bthread_created) override;
    void Debug(std::ostream &os) override;
    ubring::UBShmEndpoint* GetUBShmEp() {
        CHECK(_ub_ep != nullptr);
        return _ub_ep;
    }
    static UBShmTransport* Get(const Socket* socket);
    static int ContextInitOrDie(bool serverOrNot, const void* _options);
    int PrepareUpgradeResources(ubring::SHM* local_trx_shm,
                                const char* shm_name);
    int NegotiateUpgradeResources(ubring::SHM* local_trx_shm,
                                  const char* shm_name,
                                  uint64_t remote_shm_len,
                                  ubring::UbrDataFormat format);
    int PrepareServerUpgradeResources(ubring::SHM* remote_trx_shm,
                                      ubring::SHM* local_trx_shm,
                                      ubring::UbrDataFormat format);
    bool CommitUpgrade();
    void ActivateUpgrade(ubring::UbrDataFormat format);
    void DeactivateUpgrade();
    void FinishUpgrade();
    bool UpgradeActive() const { return _ub_state == UB_ON; }
    bool UpgradeReady() const { return _ub_ep != nullptr; }
private:
    void SetHighSpeedAvailable(bool available);

    static bool OptionsAvailableForUB(const ChannelOptions* opt);
    static bool OptionsAvailableOverUB(const ServerOptions* opt);
private:
    // The on/off state of UB
    enum UBState {
        UB_ON,
        UB_OFF,
        UB_UNKNOWN
    };
    // The UBShmEndpoint
    ubring::UBShmEndpoint* _ub_ep = nullptr;
    // Should use UB or not
    UBState _ub_state;
};
} // namespace brpc
#endif // BRPC_WITH_UBRING
#endif //BRPC_UB_TRANSPORT_H
