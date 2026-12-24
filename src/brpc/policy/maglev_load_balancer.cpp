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

MaglevLoadBalancer::TablePtr MaglevLoadBalancer::BuildTable(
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
    std::shared_ptr<Table> table = std::make_shared<Table>();
    table->servers.reserve(n);
    std::vector<Turn> turns;
    turns.reserve(n);
    uint64_t max_weight = 0;
    for (size_t i = 0; i < n; ++i) {
        const ServerHash& hash = servers[i].hash;
        const Turn turn = { (uint32_t)(hash.h1 % table_size),
                            (uint32_t)(hash.h2 % (table_size - 1)) + 1, 0, 0 };
        turns.push_back(turn);
        table->servers.push_back(servers[i].id.id);
        max_weight = std::max<uint64_t>(max_weight, servers[i].weight);
    }

    const uint32_t EMPTY = UINT32_MAX;
    table->slots.assign(table_size, EMPTY);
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
            while (table->slots[turn.next] != EMPTY) {
                turn.next += turn.skip;
                if (turn.next >= table_size) {
                    turn.next -= table_size;
                }
            }
            table->slots[turn.next] = i;
            ++turn.nslot;
            ++nfilled;
        }
    }

    const auto minmax = std::minmax_element(
        turns.begin(), turns.end(),
        [](const Turn& a, const Turn& b) { return a.nslot < b.nslot; });
    table->min_slots_per_server = minmax.first->nslot;
    table->max_slots_per_server = minmax.second->nslot;
    if (n > table_size) {
        LOG(ERROR) << n - table_size << " servers get no traffic because"
            " table_size=" << table_size << " of c_maglev is less than number"
            " of servers=" << n;
    } else if (table->min_slots_per_server < MIN_ACCURATE_SLOTS) {
        LOG(WARNING) << "Some servers only have " << table->min_slots_per_server
            << " slots in c_maglev, traffic to them may not match their"
               " weights. Consider increasing table_size=" << table_size;
    }
    return table;
}

// Modifiers return non-zero so that both buffers are always updated.
size_t MaglevLoadBalancer::ResetTable(Current& bg, const TablePtr& table) {
    bg.table = table;
    bg.all_removed = false;
    return 1;
}

size_t MaglevLoadBalancer::MarkAllRemoved(Current& bg) {
    bg.all_removed = true;
    return 1;
}

void MaglevLoadBalancer::Rebuild() {
    if (_servers.empty()) {
        _db_table.Modify(MarkAllRemoved);
        return;
    }
    std::vector<Server> servers;
    servers.reserve(_servers.size());
    for (const auto& item : _servers) {
        servers.push_back(item.second);
    }
    const TablePtr table = BuildTable(std::move(servers), _table_size);
    _db_table.Modify(ResetTable, table);
}

bool MaglevLoadBalancer::AddWithoutRebuild(const ServerId& id) {
    Server server;
    server.id = id;
    if (!GetHashingWeight(id, &server.weight)) {
        return false;
    }
    SocketUniquePtr ptr;
    if (Socket::AddressFailedAsWell(id.id, &ptr) == -1) {
        return false;
    }
    server.hash = HashServerAddress(ptr->remote_side());
    return _servers.emplace(id.id, server).second;
}

bool MaglevLoadBalancer::AddServer(const ServerId& id) {
    BAIDU_SCOPED_LOCK(_mutex);
    if (!AddWithoutRebuild(id)) {
        return false;
    }
    Rebuild();
    return true;
}

bool MaglevLoadBalancer::RemoveServer(const ServerId& id) {
    BAIDU_SCOPED_LOCK(_mutex);
    if (_servers.erase(id.id) == 0) {
        return false;
    }
    Rebuild();
    return true;
}

size_t MaglevLoadBalancer::AddServersInBatch(
    const std::vector<ServerId>& servers) {
    BAIDU_SCOPED_LOCK(_mutex);
    size_t n = 0;
    for (const ServerId& id : servers) {
        n += AddWithoutRebuild(id);
    }
    if (n != 0) {
        Rebuild();
    }
    LOG_IF(ERROR, n != servers.size())
        << "Fail to AddServersInBatch, expected " << servers.size()
        << " actually " << n;
    return n;
}

size_t MaglevLoadBalancer::RemoveServersInBatch(
    const std::vector<ServerId>& servers) {
    BAIDU_SCOPED_LOCK(_mutex);
    size_t n = 0;
    for (const ServerId& id : servers) {
        n += _servers.erase(id.id);
    }
    if (n != 0) {
        Rebuild();
    }
    return n;
}

int MaglevLoadBalancer::SelectServer(const SelectIn& in, SelectOut* out) {
    if (!in.has_request_code) {
        LOG(ERROR) << "Controller.set_request_code() is required";
        return EINVAL;
    }
    butil::DoublyBufferedData<Current>::ScopedPtr s;
    if (_db_table.Read(&s) != 0) {
        return ENOMEM;
    }
    const Table* table = s->table.get();
    if (table == nullptr) {
        return ENODATA;
    }
    const uint64_t hash = butil::fmix64(in.request_code);
    for (uint64_t i = 0; i < MAX_LOOKUPS; ++i) {
        // Change the hash rather than probe the next slot, so that keys of an
        // unavailable server spread to other servers by weight.
        const uint64_t h = (i == 0 ? hash : butil::fmix64(hash + i));
        const SocketId id = table->servers[table->slots[h % _table_size]];
        if (!ExcludedServers::IsExcluded(in.excluded, id)
            && IsServerAvailable(id, out->ptr)) {
            return 0;
        }
    }
    // Most servers are excluded or unavailable. Excluded servers are the last
    // chance.
    const size_t n = table->servers.size();
    for (const bool allow_excluded : { false, true }) {
        for (size_t i = 0; i < n; ++i) {
            const SocketId id = table->servers[(hash % n + i) % n];
            if ((allow_excluded
                 || !ExcludedServers::IsExcluded(in.excluded, id))
                && IsServerAvailable(id, out->ptr)) {
                return 0;
            }
        }
    }
    return s->all_removed ? ENODATA : EHOSTDOWN;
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

void MaglevLoadBalancer::Destroy() {
    delete this;
}

void MaglevLoadBalancer::Describe(
    std::ostream& os, const DescribeOptions& options) {
    if (!options.verbose) {
        os << "c_maglev";
        return;
    }
    os << "Maglev{table_size=" << _table_size;
    butil::DoublyBufferedData<Current>::ScopedPtr s;
    if (_db_table.Read(&s) != 0) {
        os << " fail to read _db_table";
    } else if (s->table == nullptr) {
        os << " n=0";
    } else {
        os << " n=" << s->table->servers.size()
           << " min_slots_per_server=" << s->table->min_slots_per_server
           << " max_slots_per_server=" << s->table->max_slots_per_server;
    }
    os << '}';
}

}  // namespace policy
}  // namespace brpc
