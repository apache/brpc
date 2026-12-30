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
#include <functional>                                  // std::greater
#include <iterator>                                    // std::back_inserter
#include <limits>                                      // std::numeric_limits
#include <numeric>                                     // std::iota
#include <queue>                                       // std::priority_queue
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
    if (servers.empty()) {
        return nullptr;
    }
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
    table->hashes.reserve(n);
    table->weights.reserve(n);
    std::vector<Turn> turns;
    turns.reserve(n);
    uint64_t max_weight = 0;
    // Number of previous servers with the same address.
    uint64_t ndup = 0;
    for (size_t i = 0; i < n; ++i) {
        const ServerHash& hash = servers[i].hash;
        const Turn turn = { (uint32_t)(hash.h1 % table_size),
                            (uint32_t)(hash.h2 % (table_size - 1)) + 1, 0, 0 };
        turns.push_back(turn);
        table->servers.push_back(servers[i].id.id);
        // Servers with the same address must draw differently in the fallback,
        // otherwise the heaviest one always wins. The first one keeps the hash
        // of the address so that changing its weight keeps affinity.
        ndup = (i > 0 && hash.h1 == servers[i - 1].hash.h1
                && hash.h2 == servers[i - 1].hash.h2) ? ndup + 1 : 0;
        table->hashes.push_back(
            ndup == 0 ? hash.h1 : butil::fmix64(hash.h1 + ndup));
        table->weights.push_back(servers[i].weight);
        max_weight = std::max<uint64_t>(max_weight, servers[i].weight);
    }

    const uint32_t EMPTY = UINT32_MAX;
    table->slots.assign(table_size, EMPTY);
    uint32_t nfilled = 0;
    // Servers take slots in rounds. A server with weight w takes a slot in a
    // round when round * w >= target, and target increases by max_weight after
    // each slot, so that it takes w/max_weight as many turns as the heaviest
    // one. `target' starts from 0 so that every server takes a slot in the
    // first round, otherwise servers with tiny weights may get nothing.
    // Don't check servers which are not due in each round, which is slow when
    // weights are very different. Servers due in the next round, which is the
    // common case, are in `next'. Others wait in `later'.
    typedef std::pair<uint64_t/*round*/, uint32_t/*index*/> Schedule;
    std::priority_queue<Schedule, std::vector<Schedule>,
                        std::greater<Schedule> > later;
    // Indexes of servers due in this round, ascending.
    std::vector<uint32_t> current(n);
    std::iota(current.begin(), current.end(), 0);
    std::vector<uint32_t> next;
    std::vector<uint32_t> due;
    for (uint64_t round = 1; nfilled < table_size; ++round) {
        next.clear();
        for (const uint32_t i : current) {
            if (nfilled >= table_size) {
                break;
            }
            Turn& turn = turns[i];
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
            if ((round + 1) * servers[i].weight >= turn.target) {
                next.push_back(i);
            } else {
                later.emplace((turn.target + servers[i].weight - 1)
                              / servers[i].weight, i);
            }
        }
        due.clear();
        while (!later.empty() && later.top().first == round + 1) {
            due.push_back(later.top().second);
            later.pop();
        }
        current.clear();
        std::merge(next.begin(), next.end(), due.begin(), due.end(),
                   std::back_inserter(current));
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
        LOG_EVERY_SECOND(WARNING)
            << "Some servers only have " << table->min_slots_per_server
            << " slots in c_maglev, traffic to them may not match their"
               " weights. Consider increasing table_size=" << table_size;
    }
    return table;
}

size_t MaglevLoadBalancer::ResetTable(TablePtr& bg, const TablePtr& table) {
    bg = table;
    // Non-zero so that both buffers are always updated.
    return 1;
}

void MaglevLoadBalancer::Rebuild() {
    std::vector<Server> servers;
    servers.reserve(_servers.size());
    for (const auto& item : _servers) {
        servers.push_back(item.second);
    }
    const TablePtr table = BuildTable(std::move(servers), _table_size);
    _db_table.Modify(ResetTable, table);
}

bool MaglevLoadBalancer::AddWithoutRebuild(const ServerId& id) {
    if (_servers.count(id.id) != 0) {
        return false;
    }
    Server server;
    server.id = id;
    SocketUniquePtr ptr;
    if (Socket::AddressFailedAsWell(id.id, &ptr) == -1
        || !GetHashingInfo(id, ptr->remote_side(),
                           &server.weight, &server.hash)) {
        return false;
    }
    if (HasNoAddress(ptr->remote_side())) {
        // Names must be unique. There're few sub channels, scanning is fine.
        for (const auto& item : _servers) {
            if (item.second.hash.h1 == server.hash.h1) {
                LOG(ERROR) << "Duplicated name of server in c_maglev";
                return false;
            }
        }
    }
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
    butil::DoublyBufferedData<TablePtr>::ScopedPtr s;
    if (_db_table.Read(&s) != 0) {
        return ENOMEM;
    }
    const Table* table = s->get();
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
    // Most servers are excluded or unavailable. Select among the rest by
    // weighted rendezvous hashing so that keys still spread by weights. This
    // also covers servers without slots. Excluded servers are the last chance.
    const size_t n = table->servers.size();
    for (const bool allow_excluded : { false, true }) {
        double best_draw = -std::numeric_limits<double>::infinity();
        SocketUniquePtr best;
        for (size_t i = 0; i < n; ++i) {
            const SocketId id = table->servers[i];
            const double draw = RendezvousDraw(
                butil::fmix64(table->hashes[i] ^ hash), table->weights[i]);
            if (draw > best_draw
                && (allow_excluded
                    || !ExcludedServers::IsExcluded(in.excluded, id))) {
                SocketUniquePtr ptr;
                if (IsServerAvailable(id, &ptr)) {
                    best_draw = draw;
                    best.swap(ptr);
                }
            }
        }
        if (best != nullptr) {
            out->ptr->swap(best);
            return 0;
        }
    }
    return EHOSTDOWN;
}

bool MaglevLoadBalancer::SetParameters(const butil::StringPiece& params) {
    for (butil::KeyValuePairsSplitter sp(
             params.begin(), params.end(), ' ', '='); sp; ++sp) {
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
    butil::DoublyBufferedData<TablePtr>::ScopedPtr s;
    if (_db_table.Read(&s) != 0) {
        os << " fail to read _db_table";
    } else if (*s == nullptr) {
        os << " n=0";
    } else {
        os << " n=" << (*s)->servers.size()
           << " min_slots_per_server=" << (*s)->min_slots_per_server
           << " max_slots_per_server=" << (*s)->max_slots_per_server;
    }
    os << '}';
}

}  // namespace policy
}  // namespace brpc
