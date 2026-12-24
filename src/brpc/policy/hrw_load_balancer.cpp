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


#include <algorithm>                                   // std::sort
#include <cmath>                                       // std::log
#include <limits>                                      // std::numeric_limits
#include <new>                                         // std::nothrow
#include "butil/third_party/murmurhash3/murmurhash3.h" // fmix64
#include "brpc/socket.h"
#include "brpc/policy/hrw_load_balancer.h"

namespace brpc {
namespace policy {

class HRWLoadBalancer::Groups : public Selector {
public:
    explicit Groups(std::vector<Server> servers);
    int Select(uint64_t request_code, const ExcludedServers* excluded,
               SocketUniquePtr* out) const override;
    void Describe(std::ostream& os) const override;

private:
    // Servers with same weight. `hashes' and `ids' are parallel arrays because
    // selection scans hashes only.
    struct Group {
        uint32_t weight;
        std::vector<uint64_t> hashes;
        std::vector<SocketId> ids;
    };

    // Get the server with the highest draw among those accepted by `filter'.
    // Returns INVALID_SOCKET_ID if there's none.
    template <typename Filter>
    SocketId Pick(uint64_t key, const Filter& filter) const;

    std::vector<Group> _groups;
};

HRWLoadBalancer::Groups::Groups(std::vector<Server> servers) {
    std::sort(servers.begin(), servers.end(),
              [](const Server& a, const Server& b) {
        return a.weight < b.weight;
    });
    for (const Server& server : servers) {
        if (_groups.empty() || _groups.back().weight != server.weight) {
            _groups.emplace_back();
            _groups.back().weight = server.weight;
        }
        _groups.back().hashes.push_back(server.hash.h1);
        _groups.back().ids.push_back(server.id.id);
    }
}

template <typename Filter>
SocketId HRWLoadBalancer::Groups::Pick(
    uint64_t key, const Filter& filter) const {
    SocketId best_id = INVALID_SOCKET_ID;
    double best_draw = -std::numeric_limits<double>::infinity();
    for (const Group& group : _groups) {
        const size_t n = group.hashes.size();
        size_t max_index = n;
        uint64_t max_hash = 0;
        for (size_t i = 0; i < n; ++i) {
            const uint64_t hash = butil::fmix64(group.hashes[i] ^ key);
            if ((max_index == n || hash > max_hash) && filter(group.ids[i])) {
                max_hash = hash;
                max_index = i;
            }
        }
        if (max_index == n) {
            continue;
        }
        // Map the highest 53 bits, precision of double, into (0,1).
        const double u = ((max_hash >> 11) + 0.5) / (1ULL << 53);
        const double draw = std::log(u) / group.weight;
        if (draw > best_draw) {
            best_draw = draw;
            best_id = group.ids[max_index];
        }
    }
    return best_id;
}

int HRWLoadBalancer::Groups::Select(
    uint64_t request_code, const ExcludedServers* excluded,
    SocketUniquePtr* out) const {
    const uint64_t key = butil::fmix64(request_code);
    // Addressing a socket modifies its reference count, which is contended by
    // other threads. Don't do that for each candidate in the common case.
    SocketId id = Pick(key, [](SocketId) { return true; });
    if (!ExcludedServers::IsExcluded(excluded, id)
        && IsServerAvailable(id, out)) {
        return 0;
    }
    // Excluded servers are the last chance.
    for (const bool allow_excluded : { false, true }) {
        id = Pick(key, [&](SocketId candidate) {
            SocketUniquePtr ptr;
            return (allow_excluded
                    || !ExcludedServers::IsExcluded(excluded, candidate))
                && IsServerAvailable(candidate, &ptr);
        });
        if (id != INVALID_SOCKET_ID && IsServerAvailable(id, out)) {
            return 0;
        }
    }
    return EHOSTDOWN;
}

void HRWLoadBalancer::Groups::Describe(std::ostream& os) const {
    os << "groups=[";
    for (const Group& group : _groups) {
        os << "{weight=" << group.weight << " n=" << group.ids.size() << '}';
    }
    os << ']';
}

WeightedHashingLoadBalancer::Selector* HRWLoadBalancer::NewSelector(
    std::vector<Server> servers) const {
    return new Groups(std::move(servers));
}

HRWLoadBalancer* HRWLoadBalancer::New(const butil::StringPiece& params) const {
    if (!params.empty()) {
        LOG(ERROR) << "c_hrw does not have parameters, got `" << params << "'";
        return nullptr;
    }
    return new (std::nothrow) HRWLoadBalancer;
}

void HRWLoadBalancer::Describe(
    std::ostream& os, const DescribeOptions& options) {
    if (!options.verbose) {
        os << "c_hrw";
        return;
    }
    os << "HRW{";
    DescribeSelector(os);
    os << '}';
}

}  // namespace policy
}  // namespace brpc
