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


#ifndef BRPC_POLICY_BALANCER_INDEXED_SERVER_LIST_H
#define BRPC_POLICY_BALANCER_INDEXED_SERVER_LIST_H

#include <map>
#include <vector>
#include "brpc/server_id.h"

namespace brpc {
namespace policy {

// Reuse list operations while preserving each balancer's own Servers type.
// Its DoublyBufferedData specialization owns a separate TLS identifier space.
template <typename Servers>
struct IndexedServerListOperations {
    static bool Add(Servers& bg, const ServerId& id) {
        if (bg.server_list.capacity() < 128) {
            bg.server_list.reserve(128);
        }
        std::map<ServerId, size_t>::iterator it = bg.server_map.find(id);
        if (it != bg.server_map.end()) {
            return false;
        }
        bg.server_map[id] = bg.server_list.size();
        bg.server_list.push_back(id);
        return true;
    }

    static bool Remove(Servers& bg, const ServerId& id) {
        std::map<ServerId, size_t>::iterator it = bg.server_map.find(id);
        if (it != bg.server_map.end()) {
            const size_t index = it->second;
            bg.server_list[index] = bg.server_list.back();
            bg.server_map[bg.server_list[index]] = index;
            bg.server_list.pop_back();
            bg.server_map.erase(it);
            return true;
        }
        return false;
    }

    static size_t BatchAdd(
        Servers& bg, const std::vector<ServerId>& servers) {
        size_t count = 0;
        for (size_t i = 0; i < servers.size(); ++i) {
            if (Add(bg, servers[i])) {
                ++count;
            }
        }
        return count;
    }

    static size_t BatchRemove(
        Servers& bg, const std::vector<ServerId>& servers) {
        size_t count = 0;
        for (size_t i = 0; i < servers.size(); ++i) {
            if (Remove(bg, servers[i])) {
                ++count;
            }
        }
        return count;
    }
};

}  // namespace policy
}  // namespace brpc

#endif  // BRPC_POLICY_BALANCER_INDEXED_SERVER_LIST_H
