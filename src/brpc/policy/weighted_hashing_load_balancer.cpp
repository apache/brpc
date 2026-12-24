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
#include "butil/strings/string_number_conversions.h"   // StringToUint
#include "butil/third_party/murmurhash3/murmurhash3.h" // MurmurHash3_x64_128
#include "brpc/socket.h"
#include "brpc/policy/weighted_hashing_load_balancer.h"

namespace brpc {
namespace policy {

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

size_t WeightedHashingLoadBalancer::ResetSelector(
    SelectorPtr& bg, const SelectorPtr& selector) {
    bg = selector;
    // Non-zero so that both buffers are always updated.
    return 1;
}

void WeightedHashingLoadBalancer::Rebuild() {
    SelectorPtr selector;
    if (!_servers.empty()) {
        std::vector<Server> servers;
        servers.reserve(_servers.size());
        for (const auto& item : _servers) {
            servers.push_back(item.second);
        }
        selector.reset(NewSelector(std::move(servers)));
    }
    _db_selector.Modify(ResetSelector, selector);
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
        Rebuild();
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
        Rebuild();
    }
    return n;
}

int WeightedHashingLoadBalancer::SelectServer(
    const SelectIn& in, SelectOut* out) {
    if (!in.has_request_code) {
        LOG(ERROR) << "Controller.set_request_code() is required";
        return EINVAL;
    }
    butil::DoublyBufferedData<SelectorPtr>::ScopedPtr s;
    if (_db_selector.Read(&s) != 0) {
        return ENOMEM;
    }
    if (*s == nullptr) {
        return ENODATA;
    }
    return (*s)->Select(in.request_code, in.excluded, out->ptr);
}

void WeightedHashingLoadBalancer::Destroy() {
    delete this;
}

bool WeightedHashingLoadBalancer::DescribeSelector(std::ostream& os) {
    butil::DoublyBufferedData<SelectorPtr>::ScopedPtr s;
    if (_db_selector.Read(&s) != 0 || *s == nullptr) {
        return false;
    }
    (*s)->Describe(os);
    return true;
}

}  // namespace policy
}  // namespace brpc
