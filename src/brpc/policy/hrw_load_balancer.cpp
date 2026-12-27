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


#include <algorithm>                                   // std::find
#include <limits>                                      // std::numeric_limits
#include <new>                                         // std::nothrow
#include "brpc/socket.h"
#include "brpc/policy/hrw_load_balancer.h"
#include "brpc/policy/weighted_hashing.h"

namespace brpc {
namespace policy {

bool HRWLoadBalancer::MakeServer(const ServerId& id, Server* server) {
    SocketUniquePtr ptr;
    if (Socket::AddressFailedAsWell(id.id, &ptr) == -1) {
        return false;
    }
    ServerHash hash;
    if (!GetHashingInfo(id, ptr->remote_side(), &server->weight, &hash)) {
        return false;
    }
    server->id = id.id;
    server->hash = hash.h1;
    server->has_name = HasNoAddress(ptr->remote_side());
    return true;
}

bool HRWLoadBalancer::Add(Servers& bg, const Server& server) {
    if (bg.weight_map.seek(server.id) != nullptr) {
        return false;
    }
    if (server.has_name) {
        // Names must be unique. There're few sub channels, scanning is fine.
        for (const Group& g : bg.groups) {
            if (std::find(g.hashes.begin(), g.hashes.end(), server.hash)
                != g.hashes.end()) {
                LOG(ERROR) << "Duplicated name of server in c_hrw";
                return false;
            }
        }
    }
    bg.weight_map[server.id] = server.weight;
    // Groups are sorted by weight, there may be many of them.
    auto group = std::lower_bound(
        bg.groups.begin(), bg.groups.end(), server.weight,
        [](const Group& g, uint32_t weight) { return g.weight < weight; });
    if (group == bg.groups.end() || group->weight != server.weight) {
        group = bg.groups.emplace(group);
        group->weight = server.weight;
    }
    group->hashes.push_back(server.hash);
    group->ids.push_back(server.id);
    return true;
}

size_t HRWLoadBalancer::BatchAdd(
    Servers& bg, const std::vector<Server>& servers) {
    size_t count = 0;
    for (const Server& server : servers) {
        count += Add(bg, server);
    }
    return count;
}

size_t HRWLoadBalancer::BatchRemove(
    Servers& bg, const std::vector<ServerId>& servers) {
    size_t count = 0;
    for (const ServerId& id : servers) {
        count += bg.weight_map.erase(id.id);
    }
    if (count == 0) {
        return 0;
    }
    // Compact all groups in one pass rather than searching for each server,
    // which is quadratic.
    size_t ngroup = 0;
    for (Group& group : bg.groups) {
        size_t n = 0;
        for (size_t i = 0; i < group.ids.size(); ++i) {
            if (bg.weight_map.seek(group.ids[i]) != nullptr) {
                group.hashes[n] = group.hashes[i];
                group.ids[n] = group.ids[i];
                ++n;
            }
        }
        group.hashes.resize(n);
        group.ids.resize(n);
        if (n != 0) {
            std::swap(bg.groups[ngroup++], group);
        }
    }
    bg.groups.resize(ngroup);
    return count;
}

bool HRWLoadBalancer::AddServer(const ServerId& id) {
    Server server;
    return MakeServer(id, &server) && _db_servers.Modify(Add, server);
}

bool HRWLoadBalancer::RemoveServer(const ServerId& id) {
    return RemoveServersInBatch(std::vector<ServerId>(1, id)) != 0;
}

size_t HRWLoadBalancer::AddServersInBatch(
    const std::vector<ServerId>& servers) {
    std::vector<Server> valid_servers;
    valid_servers.reserve(servers.size());
    for (const ServerId& id : servers) {
        Server server;
        if (MakeServer(id, &server)) {
            valid_servers.push_back(server);
        }
    }
    const size_t n = _db_servers.Modify(BatchAdd, valid_servers);
    LOG_IF(ERROR, n != servers.size())
        << "Fail to AddServersInBatch, expected " << servers.size()
        << " actually " << n;
    return n;
}

size_t HRWLoadBalancer::RemoveServersInBatch(
    const std::vector<ServerId>& servers) {
    return _db_servers.Modify(BatchRemove, servers);
}

template <typename Filter>
SocketId HRWLoadBalancer::Pick(const Servers& servers, uint64_t key,
                               const Filter& filter) {
    SocketId best_id = INVALID_SOCKET_ID;
    double best_draw = -std::numeric_limits<double>::infinity();
    for (const Group& group : servers.groups) {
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
        const double draw = RendezvousDraw(max_hash, group.weight);
        if (draw > best_draw) {
            best_draw = draw;
            best_id = group.ids[max_index];
        }
    }
    return best_id;
}

int HRWLoadBalancer::SelectServer(const SelectIn& in, SelectOut* out) {
    if (!in.has_request_code) {
        LOG(ERROR) << "Controller.set_request_code() is required";
        return EINVAL;
    }
    butil::DoublyBufferedData<Servers>::ScopedPtr s;
    if (_db_servers.Read(&s) != 0) {
        return ENOMEM;
    }
    if (s->groups.empty()) {
        return ENODATA;
    }
    const uint64_t key = butil::fmix64(in.request_code);
    // Addressing a socket modifies its reference count, which is contended by
    // other threads. Don't do that for each candidate in the common case.
    SocketId id = Pick(*s, key, [](SocketId) { return true; });
    if (!ExcludedServers::IsExcluded(in.excluded, id)
        && IsServerAvailable(id, out->ptr)) {
        return 0;
    }
    // Excluded servers are the last chance.
    for (const bool allow_excluded : { false, true }) {
        // A candidate may fail after being picked, pick again so that other
        // candidates are tried before excluded ones. Bounded in case that
        // servers keep failing and reviving.
        for (size_t i = 0; i < s->weight_map.size(); ++i) {
            id = Pick(*s, key, [&](SocketId candidate) {
                SocketUniquePtr ptr;
                return (allow_excluded
                        || !ExcludedServers::IsExcluded(in.excluded, candidate))
                    && IsServerAvailable(candidate, &ptr);
            });
            if (id == INVALID_SOCKET_ID) {
                break;
            }
            if (IsServerAvailable(id, out->ptr)) {
                return 0;
            }
        }
    }
    return EHOSTDOWN;
}

HRWLoadBalancer* HRWLoadBalancer::New(const butil::StringPiece& params) const {
    if (!params.empty()) {
        LOG(ERROR) << "c_hrw does not have parameters, got `" << params << "'";
        return nullptr;
    }
    return new (std::nothrow) HRWLoadBalancer;
}

void HRWLoadBalancer::Destroy() {
    delete this;
}

void HRWLoadBalancer::Describe(
    std::ostream& os, const DescribeOptions& options) {
    if (!options.verbose) {
        os << "c_hrw";
        return;
    }
    os << "HRW{";
    butil::DoublyBufferedData<Servers>::ScopedPtr s;
    if (_db_servers.Read(&s) != 0) {
        os << "fail to read _db_servers";
    } else {
        os << "n=" << s->weight_map.size() << " groups=[";
        for (const Group& group : s->groups) {
            os << "{weight=" << group.weight << " n=" << group.ids.size() << '}';
        }
        os << ']';
    }
    os << '}';
}

}  // namespace policy
}  // namespace brpc
