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


#ifndef BRPC_POLICY_HRW_LOAD_BALANCER_H
#define BRPC_POLICY_HRW_LOAD_BALANCER_H

#include <vector>
#include "butil/containers/doubly_buffered_data.h"     // DoublyBufferedData
#include "butil/containers/flat_map.h"                 // butil::FlatMap
#include "brpc/load_balancer.h"

namespace brpc {
namespace policy {

// Weighted rendezvous hashing, also known as highest random weight(HRW).
// Each server draws ln(u) / weight for a request_code, where u in (0,1) is the
// hash of the request_code and the server, and the highest draw wins. This is
// what straw2 buckets of Ceph CRUSH do.
// Servers with same weight are grouped: the largest hash in a group is also
// the highest draw, so ln() is only computed once for each distinct weight.
class HRWLoadBalancer : public LoadBalancer {
public:
    bool AddServer(const ServerId& id) override;
    bool RemoveServer(const ServerId& id) override;
    size_t AddServersInBatch(const std::vector<ServerId>& servers) override;
    size_t RemoveServersInBatch(const std::vector<ServerId>& servers) override;
    int SelectServer(const SelectIn& in, SelectOut* out) override;
    HRWLoadBalancer* New(const butil::StringPiece& params) const override;
    void Destroy() override;
    void Describe(std::ostream& os, const DescribeOptions&) override;

private:
    struct Server {
        SocketId id;
        uint32_t weight;
        uint64_t hash;
    };
    // Servers with same weight. `hashes' and `ids' are parallel arrays because
    // selection scans hashes only.
    struct Group {
        uint32_t weight;
        std::vector<uint64_t> hashes;
        std::vector<SocketId> ids;
    };
    struct Servers {
        // Servers to select from. When all servers are removed, they're kept
        // here until new ones are added, see BatchRemove().
        std::vector<Group> groups;
        // Maps SocketId of added servers to weight.
        butil::FlatMap<SocketId, uint32_t> weight_map;
    };

    static bool MakeServer(const ServerId& id, Server* server);
    static bool Add(Servers& bg, const Server& server);
    static void RemoveFromGroup(Servers& bg, SocketId id, uint32_t weight);
    static size_t BatchAdd(Servers& bg, const std::vector<Server>& servers);
    static size_t BatchRemove(Servers& bg, const std::vector<ServerId>& servers);

    // Get the server with the highest draw among those accepted by `filter'.
    // Returns INVALID_SOCKET_ID if there's none.
    template <typename Filter>
    static SocketId Pick(const Servers& servers, uint64_t key,
                         const Filter& filter);

    butil::DoublyBufferedData<Servers> _db_servers;
};

}  // namespace policy
}  // namespace brpc

#endif  // BRPC_POLICY_HRW_LOAD_BALANCER_H
