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


#ifndef BRPC_POLICY_MAGLEV_LOAD_BALANCER_H
#define BRPC_POLICY_MAGLEV_LOAD_BALANCER_H

#include <map>
#include <memory>                                      // std::shared_ptr
#include <vector>
#include "butil/containers/doubly_buffered_data.h"     // DoublyBufferedData
#include "butil/synchronization/lock.h"                // butil::Mutex
#include "brpc/load_balancer.h"
#include "brpc/policy/weighted_hashing.h"             // ServerHash

namespace brpc {
namespace policy {

// Weighted Maglev hashing("Maglev: A Fast and Reliable Software Network Load
// Balancer", Eisenbud et al., NSDI 2016).
// Servers take turns to fill a lookup table of prime size, a server with
// weight w takes w/max_weight as many turns as the heaviest one. Selection is
// a table lookup by request_code. The table is rebuilt when servers change.
class MaglevLoadBalancer : public LoadBalancer {
public:
    MaglevLoadBalancer();
    bool AddServer(const ServerId& id) override;
    bool RemoveServer(const ServerId& id) override;
    size_t AddServersInBatch(const std::vector<ServerId>& servers) override;
    size_t RemoveServersInBatch(const std::vector<ServerId>& servers) override;
    int SelectServer(const SelectIn& in, SelectOut* out) override;
    MaglevLoadBalancer* New(const butil::StringPiece& params) const override;
    void Destroy() override;
    void Describe(std::ostream& os, const DescribeOptions&) override;

private:
    struct Server {
        ServerId id;
        uint32_t weight;
        ServerHash hash;
    };
    // Immutable after being built, shared by both buffers of _db_table.
    struct Table {
        std::vector<SocketId> servers;
        // Indexes into `servers'.
        std::vector<uint32_t> slots;
        size_t min_slots_per_server;
        size_t max_slots_per_server;
    };
    typedef std::shared_ptr<const Table> TablePtr;
    struct Current {
        Current() : all_removed(false) {}
        TablePtr table;
        // True if all servers in `table' were removed.
        bool all_removed;
    };

    static TablePtr BuildTable(std::vector<Server> servers, uint32_t table_size);
    static size_t ResetTable(Current& bg, const TablePtr& table);
    static size_t MarkAllRemoved(Current& bg);

    bool SetParameters(const butil::StringPiece& params);
    // Following methods must be called with _mutex held.
    bool AddWithoutRebuild(const ServerId& id);
    // Keep the last table if all servers were removed, which happens when
    // weights of all servers are changed: they are removed before being added
    // back. The table is still used in between, whose sockets are still valid.
    // If the servers are really gone, the sockets are failed and SelectServer()
    // returns ENODATA.
    void Rebuild();

    uint32_t _table_size;
    butil::Mutex _mutex;
    std::map<SocketId, Server> _servers;
    butil::DoublyBufferedData<Current> _db_table;
};

}  // namespace policy
}  // namespace brpc

#endif  // BRPC_POLICY_MAGLEV_LOAD_BALANCER_H
