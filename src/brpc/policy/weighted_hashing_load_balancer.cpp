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


#include <string.h>                                    // strlen
#include <gflags/gflags.h>
#include "butil/strings/string_number_conversions.h"   // StringToUint
#include "butil/third_party/murmurhash3/murmurhash3.h" // MurmurHash3_x64_128
#include "butil/time.h"                                // cpuwide_time_us
#include "brpc/reloadable_flags.h"
#include "brpc/socket.h"
#include "brpc/policy/weighted_hashing_load_balancer.h"

namespace brpc {
namespace policy {

DEFINE_int32(weighted_hashing_remove_delay_ms, 0,
             "If this is positive, servers removed from c_maglev and c_hrw may "
             "still be selected within so many milliseconds if they're "
             "available and no servers are added, so that servers are not lost "
             "when their weights are changed. 0 means removing immediately");

static bool ValidateRemoveDelay(const char*, int32_t delay_ms) {
    return delay_ms >= 0;
}
BRPC_VALIDATE_GFLAG(weighted_hashing_remove_delay_ms, ValidateRemoveDelay);

ServerHash HashServerAddress(const butil::EndPoint& addr) {
    const butil::EndPointStr str = butil::endpoint2str(addr);
    ServerHash hash;
    butil::MurmurHash3_x64_128(str.c_str(), strlen(str.c_str()), 0, &hash);
    return hash;
}

// Get weight from tag of the server as wrr/wr do: an empty, invalid or zero
// weight falls back to -default_weight_of_wlb. The only difference is that an
// empty tag means 1 when the flag is not set, so that servers without weights
// can be used directly.
// Returns false if the server should not be added.
static bool GetWeight(const ServerId& server, uint32_t* weight) {
    if (butil::StringToUint(server.tag, weight) && *weight > 0) {
        return true;
    }
    if (FLAGS_default_weight_of_wlb > 0) {
        LOG(WARNING) << "Invalid weight=`" << server.tag << "', use "
                     << FLAGS_default_weight_of_wlb << " instead";
        *weight = FLAGS_default_weight_of_wlb;
        return true;
    }
    if (server.tag.empty()) {
        *weight = 1;
        return true;
    }
    LOG(ERROR) << "Invalid weight=`" << server.tag << "'";
    return false;
}

// Modifiers return non-zero so that both buffers are always updated.
size_t WeightedHashingLoadBalancer::OnAdded(
    State& bg, const SelectorPtr& current) {
    bg.current = current;
    bg.previous.reset();
    return 1;
}

size_t WeightedHashingLoadBalancer::OnRemoved(
    State& bg, const SelectorPtr& current, int64_t now_us, int64_t delay_us) {
    if (delay_us <= 0) {
        bg.previous.reset();
    } else if (bg.previous == nullptr || now_us >= bg.previous_expire_us) {
        // Otherwise don't extend the delay of servers removed before.
        bg.previous = bg.current;
        bg.previous_expire_us = now_us + delay_us;
    }
    bg.current = current;
    return 1;
}

WeightedHashingLoadBalancer::SelectorPtr
WeightedHashingLoadBalancer::BuildSelector() const {
    if (_servers.empty()) {
        return nullptr;
    }
    std::vector<Server> servers;
    servers.reserve(_servers.size());
    for (const auto& item : _servers) {
        servers.push_back(item.second);
    }
    return SelectorPtr(NewSelector(std::move(servers)));
}

bool WeightedHashingLoadBalancer::AddServer(const ServerId& id) {
    return AddServersInBatch(std::vector<ServerId>(1, id)) != 0;
}

bool WeightedHashingLoadBalancer::RemoveServer(const ServerId& id) {
    return RemoveServersInBatch(std::vector<ServerId>(1, id)) != 0;
}

size_t WeightedHashingLoadBalancer::AddServersInBatch(
    const std::vector<ServerId>& servers) {
    BAIDU_SCOPED_LOCK(_mutex);
    size_t n = 0;
    for (const ServerId& id : servers) {
        Server server;
        server.id = id;
        SocketUniquePtr ptr;
        if (!GetWeight(id, &server.weight)
            || Socket::AddressFailedAsWell(id.id, &ptr) == -1) {
            continue;
        }
        server.hash = HashServerAddress(ptr->remote_side());
        n += _servers.emplace(id.id, server).second;
    }
    if (n != 0) {
        _db_state.Modify(OnAdded, BuildSelector());
    }
    LOG_IF(ERROR, n != servers.size())
        << "Fail to AddServersInBatch, expected " << servers.size()
        << " actually " << n;
    return n;
}

size_t WeightedHashingLoadBalancer::RemoveServersInBatch(
    const std::vector<ServerId>& servers) {
    BAIDU_SCOPED_LOCK(_mutex);
    size_t n = 0;
    for (const ServerId& id : servers) {
        n += _servers.erase(id.id);
    }
    if (n != 0) {
        const SelectorPtr current = BuildSelector();
        _db_state.Modify(OnRemoved, current, butil::cpuwide_time_us(),
                         FLAGS_weighted_hashing_remove_delay_ms * 1000L);
    }
    return n;
}

int WeightedHashingLoadBalancer::SelectServer(
    const SelectIn& in, SelectOut* out) {
    if (!in.has_request_code) {
        LOG(ERROR) << "Controller.set_request_code() is required";
        return EINVAL;
    }
    butil::DoublyBufferedData<State>::ScopedPtr s;
    if (_db_state.Read(&s) != 0) {
        return ENOMEM;
    }
    if (s->previous != nullptr
        && butil::cpuwide_time_us() < s->previous_expire_us
        && s->previous->Select(in.request_code, in.excluded, out->ptr) == 0) {
        return 0;
    }
    if (s->current == nullptr) {
        return ENODATA;
    }
    return s->current->Select(in.request_code, in.excluded, out->ptr);
}

void WeightedHashingLoadBalancer::Destroy() {
    delete this;
}

bool WeightedHashingLoadBalancer::DescribeSelector(std::ostream& os) {
    butil::DoublyBufferedData<State>::ScopedPtr s;
    if (_db_state.Read(&s) != 0 || s->current == nullptr) {
        return false;
    }
    s->current->Describe(os);
    return true;
}

}  // namespace policy
}  // namespace brpc
