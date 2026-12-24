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


#ifndef BRPC_POLICY_WEIGHTED_HASHING_LOAD_BALANCER_H
#define BRPC_POLICY_WEIGHTED_HASHING_LOAD_BALANCER_H

#include <map>
#include <memory>                                      // std::shared_ptr
#include <stdint.h>
#include <vector>
#include "butil/containers/doubly_buffered_data.h"     // DoublyBufferedData
#include "butil/endpoint.h"                            // butil::EndPoint
#include "butil/synchronization/lock.h"                // butil::Mutex
#include "brpc/load_balancer.h"

namespace brpc {
namespace policy {

struct ServerHash {
    uint64_t h1;
    uint64_t h2;
};

// Hash the address only. If the weight was hashed as well, changing it would
// remap all keys of the server.
ServerHash HashServerAddress(const butil::EndPoint& addr);

// Base of consistent hashing with weights(c_maglev and c_hrw), which manages
// servers and leaves the algorithm to Selector.
class WeightedHashingLoadBalancer : public LoadBalancer {
public:
    bool AddServer(const ServerId& id) override;
    bool RemoveServer(const ServerId& id) override;
    size_t AddServersInBatch(const std::vector<ServerId>& servers) override;
    size_t RemoveServersInBatch(const std::vector<ServerId>& servers) override;
    int SelectServer(const SelectIn& in, SelectOut* out) override;
    void Destroy() override;

protected:
    struct Server {
        ServerId id;
        uint32_t weight;
        ServerHash hash;
    };

    // Select from a fixed set of servers. Must be immutable after being built
    // because it's shared by threads and both buffers of _db_selector.
    class Selector {
    public:
        virtual ~Selector() {}
        // Returns 0 on success, EHOSTDOWN if no server is available.
        virtual int Select(uint64_t request_code,
                           const ExcludedServers* excluded,
                           SocketUniquePtr* out) const = 0;
        virtual void Describe(std::ostream& os) const = 0;
    };

    // `servers' is not empty.
    virtual Selector* NewSelector(std::vector<Server> servers) const = 0;

    // Returns false if there're no servers.
    bool DescribeSelector(std::ostream& os);

private:
    typedef std::shared_ptr<const Selector> SelectorPtr;

    static size_t ResetSelector(SelectorPtr& bg, const SelectorPtr& selector);

    // Build a selector from _servers and switch to it.
    // Must be called with _mutex held.
    void Rebuild();

    butil::Mutex _mutex;
    std::map<SocketId, Server> _servers;
    // Null if there're no servers.
    butil::DoublyBufferedData<SelectorPtr> _db_selector;
};

}  // namespace policy
}  // namespace brpc

#endif  // BRPC_POLICY_WEIGHTED_HASHING_LOAD_BALANCER_H
