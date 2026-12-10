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

#ifndef BRPC_TRANSPORT_H
#define BRPC_TRANSPORT_H
#include "brpc/input_messenger.h"
#include "brpc/socket.h"
#include "brpc/details/server_tls_task_binding.h"
#include "bthread/bthread.h"
#include "server.h"

namespace brpc {
DECLARE_bool(usercode_in_pthread);
using OnEdgeTrigger = std::function<void (Socket*)>;
class Transport {
    friend class TransportFactory;
public:
    static void* OnEdge(void* arg) {
        // the enclosed Socket is valid and free to access inside this function.
        SocketUniquePtr s(static_cast<Socket*>(arg));
        const OnEdgeTrigger on_edge_trigger = s->_transport->GetOnEdgeTrigger();
        on_edge_trigger(s.get());
        return nullptr;
    }

    static void* ProcessInputMessage(void* void_arg) {
        InputMessageBase* msg = static_cast<InputMessageBase*>(void_arg);
        msg->_process(msg);
        return nullptr;
    }
    virtual ~Transport() = default;
    virtual void Init(Socket* socket, const SocketOptions& options) = 0;
    virtual void Release() = 0;
    virtual int Reset(int32_t expected_nref) = 0;
    virtual std::shared_ptr<AppConnect> Connect() = 0;
    virtual int CutFromIOBuf(butil::IOBuf* buf) = 0;
    virtual ssize_t CutFromIOBufList(butil::IOBuf** buf, size_t ndata) = 0;
    virtual int WaitEpollOut(butil::atomic<int>* _epollout_butex, bool pollin, timespec duetime) = 0;
    virtual void ProcessEvent(bthread_attr_t attr) = 0;
    virtual void QueueMessage(InputMessageClosure& input_msg, int* num_bthread_created, bool last_msg) = 0;
    virtual void Debug(std::ostream &os) = 0;

    bool HasOnEdgeTrigger() {
        return _on_edge_trigger != nullptr;
    }
    OnEdgeTrigger GetOnEdgeTrigger() {
        return _on_edge_trigger;
    }
protected:
    // Managed events must acquire a task lease before becoming runnable.
    bool ProcessManagedEvent(const bthread_attr_t& attr) {
        if (_socket->server_tls_producer() == nullptr) {
            return false;
        }
        Socket* socket = _socket;
        details::ServerTLSTaskScope scope(socket->server_tls_producer());
        bthread_t tid;
        const int rc = bthread_start_background(&tid, &attr, OnEdge, socket);
        if (rc != 0) {
            socket->SetFailed(rc, "Fail to start managed input event");
            socket->Dereference();
        }
        return true;
    }

    bool QueueManagedMessage(InputMessageClosure& input_msg,
                             int* num_bthread_created) {
        if (_socket->server_tls_producer() == nullptr) {
            return false;
        }
        InputMessageBase* msg = input_msg.release();
        if (msg == nullptr) {
            return true;
        }
        details::ServerTLSTaskScope scope(_socket->server_tls_producer());
        bthread_attr_t attr =
            (FLAGS_usercode_in_pthread ? BTHREAD_ATTR_PTHREAD : BTHREAD_ATTR_NORMAL) |
            BTHREAD_NOSIGNAL;
        attr.keytable_pool = _socket->keytable_pool();
        attr.tag = bthread_self_tag();
        bthread_attr_set_name(&attr, "ProcessInputMessage");
        bthread_t tid;
        const int rc = bthread_start_background(
            &tid, &attr, ProcessInputMessage, msg);
        if (rc == 0) {
            ++*num_bthread_created;
        } else {
            _socket->SetFailed(rc, "Fail to start managed input message");
            msg->Destroy();
        }
        return true;
    }

    Socket* _socket;
    std::shared_ptr<AppConnect> _default_connect;
    OnEdgeTrigger _on_edge_trigger;
};
}
#endif //BRPC_TRANSPORT_H