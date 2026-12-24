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
#include <new>                                         // std::nothrow
#include <stdint.h>                                    // UINT32_MAX
#include <gflags/gflags.h>
#include "butil/string_splitter.h"                     // KeyValuePairsSplitter
#include "butil/strings/string_number_conversions.h"   // StringToUint
#include "butil/third_party/murmurhash3/murmurhash3.h" // fmix64
#include "brpc/reloadable_flags.h"
#include "brpc/socket.h"
#include "brpc/policy/maglev_load_balancer.h"

namespace brpc {
namespace policy {

DEFINE_uint32(maglev_table_size, 65537,
              "Default size of the lookup table in c_maglev, must be a prime "
              "number not greater than 5000011, overridable per channel with "
              "the `table_size' parameter");

namespace {
const uint32_t MAX_TABLE_SIZE = 5000011;
// A server with fewer slots deviates from its weight by more than about 5%.
const size_t MIN_ACCURATE_SLOTS = 20;
// Lookups with different hashes before falling back to scanning all servers.
const uint64_t MAX_LOOKUPS = 16;

bool IsValidTableSize(uint32_t size) {
    if (size < 2 || size > MAX_TABLE_SIZE) {
        return false;
    }
    for (uint32_t i = 2; i * i <= size; ++i) {
        if (size % i == 0) {
            return false;
        }
    }
    return true;
}

bool ValidateTableSize(const char*, uint32_t size) {
    return IsValidTableSize(size);
}
}  // namespace

BRPC_VALIDATE_GFLAG(maglev_table_size, ValidateTableSize);

MaglevLoadBalancer::MaglevLoadBalancer()
    : _table_size(FLAGS_maglev_table_size) {}

class MaglevLoadBalancer::Table : public Selector {
public:
    Table(std::vector<Server> servers, uint32_t table_size);
    int Select(uint64_t request_code, const ExcludedServers* excluded,
               SocketUniquePtr* out) const override;
    void Describe(std::ostream& os) const override;

private:
    std::vector<SocketId> _servers;
    // Indexes into `_servers'.
    std::vector<uint32_t> _slots;
    size_t _min_slots_per_server;
    size_t _max_slots_per_server;
};

MaglevLoadBalancer::Table::Table(
    std::vector<Server> servers, uint32_t table_size) {
    // The table depends on the order of filling, which must be same in all
    // clients. Neither SocketId nor EndPoint can be compared: the latter orders
    // IPv6 and unix socket addresses by ids allocated in the process.
    std::sort(servers.begin(), servers.end(),
              [](const Server& a, const Server& b) {
        if (a.hash.h1 != b.hash.h1) {
            return a.hash.h1 < b.hash.h1;
        }
        if (a.hash.h2 != b.hash.h2) {
            return a.hash.h2 < b.hash.h2;
        }
        return a.id.tag < b.id.tag;
    });

    struct Turn {
        uint32_t next;
        uint32_t skip;
        uint64_t target;
        size_t nslot;
    };
    const size_t n = servers.size();
    _servers.reserve(n);
    std::vector<Turn> turns;
    turns.reserve(n);
    uint64_t max_weight = 0;
    for (size_t i = 0; i < n; ++i) {
        const ServerHash& hash = servers[i].hash;
        const Turn turn = { (uint32_t)(hash.h1 % table_size),
                            (uint32_t)(hash.h2 % (table_size - 1)) + 1, 0, 0 };
        turns.push_back(turn);
        _servers.push_back(servers[i].id.id);
        max_weight = std::max<uint64_t>(max_weight, servers[i].weight);
    }

    const uint32_t EMPTY = UINT32_MAX;
    _slots.assign(table_size, EMPTY);
    uint32_t nfilled = 0;
    // `target' starts from 0 so that every server takes a slot in the first
    // round, otherwise servers with tiny weights may get nothing.
    for (uint64_t round = 1; nfilled < table_size; ++round) {
        for (size_t i = 0; i < n && nfilled < table_size; ++i) {
            Turn& turn = turns[i];
            if (round * servers[i].weight < turn.target) {
                continue;
            }
            turn.target += max_weight;
            while (_slots[turn.next] != EMPTY) {
                turn.next += turn.skip;
                if (turn.next >= table_size) {
                    turn.next -= table_size;
                }
            }
            _slots[turn.next] = i;
            ++turn.nslot;
            ++nfilled;
        }
    }

    const auto minmax = std::minmax_element(
        turns.begin(), turns.end(),
        [](const Turn& a, const Turn& b) { return a.nslot < b.nslot; });
    _min_slots_per_server = minmax.first->nslot;
    _max_slots_per_server = minmax.second->nslot;
    if (n > table_size) {
        LOG(ERROR) << n - table_size << " servers get no traffic because"
            " table_size=" << table_size << " of c_maglev is less than number"
            " of servers=" << n;
    } else if (_min_slots_per_server < MIN_ACCURATE_SLOTS) {
        LOG(WARNING) << "Some servers only have " << _min_slots_per_server
            << " slots in c_maglev, traffic to them may not match their"
               " weights. Consider increasing table_size=" << table_size;
    }
}

int MaglevLoadBalancer::Table::Select(
    uint64_t request_code, const ExcludedServers* excluded,
    SocketUniquePtr* out) const {
    const uint64_t hash = butil::fmix64(request_code);
    for (uint64_t i = 0; i < MAX_LOOKUPS; ++i) {
        // Change the hash rather than probe the next slot, so that keys of an
        // unavailable server spread to other servers by weight.
        const uint64_t h = (i == 0 ? hash : butil::fmix64(hash + i));
        const SocketId id = _servers[_slots[h % _slots.size()]];
        if (!ExcludedServers::IsExcluded(excluded, id)
            && IsServerAvailable(id, out)) {
            return 0;
        }
    }
    // Most servers are excluded or unavailable. Excluded servers are the last
    // chance.
    const size_t n = _servers.size();
    for (const bool allow_excluded : { false, true }) {
        for (size_t i = 0; i < n; ++i) {
            const SocketId id = _servers[(hash % n + i) % n];
            if ((allow_excluded
                 || !ExcludedServers::IsExcluded(excluded, id))
                && IsServerAvailable(id, out)) {
                return 0;
            }
        }
    }
    return EHOSTDOWN;
}

void MaglevLoadBalancer::Table::Describe(std::ostream& os) const {
    os << " n=" << _servers.size()
       << " min_slots_per_server=" << _min_slots_per_server
       << " max_slots_per_server=" << _max_slots_per_server;
}

WeightedHashingLoadBalancer::Selector* MaglevLoadBalancer::NewSelector(
    std::vector<Server> servers) const {
    return new Table(std::move(servers), _table_size);
}

bool MaglevLoadBalancer::SetParameters(const butil::StringPiece& params) {
    for (butil::KeyValuePairsSplitter sp(params.begin(), params.end(), ' ', '=');
         sp; ++sp) {
        if (sp.key() != "table_size") {
            LOG(ERROR) << "Unknown parameter " << sp.key_and_value();
            return false;
        }
        unsigned table_size = 0;
        if (!butil::StringToUint(sp.value().as_string(), &table_size)
            || !IsValidTableSize(table_size)) {
            LOG(ERROR) << "Invalid table_size=`" << sp.value()
                       << "', must be a prime number not greater than "
                       << MAX_TABLE_SIZE;
            return false;
        }
        _table_size = table_size;
    }
    return true;
}

MaglevLoadBalancer* MaglevLoadBalancer::New(
    const butil::StringPiece& params) const {
    MaglevLoadBalancer* lb = new (std::nothrow) MaglevLoadBalancer;
    if (lb && !lb->SetParameters(params)) {
        delete lb;
        lb = nullptr;
    }
    return lb;
}

void MaglevLoadBalancer::Describe(
    std::ostream& os, const DescribeOptions& options) {
    if (!options.verbose) {
        os << "c_maglev";
        return;
    }
    os << "Maglev{table_size=" << _table_size;
    if (!DescribeSelector(os)) {
        os << " n=0";
    }
    os << '}';
}

}  // namespace policy
}  // namespace brpc
