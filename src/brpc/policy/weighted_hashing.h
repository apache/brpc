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


#ifndef BRPC_POLICY_WEIGHTED_HASHING_H
#define BRPC_POLICY_WEIGHTED_HASHING_H

#include <stdint.h>
#include <math.h>                                      // log
#include <string.h>                                    // strlen, memcpy
#include <string>
#include "butil/build_config.h"                        // ARCH_CPU_LITTLE_ENDIAN
#include "butil/endpoint.h"                            // endpoint2str
#include "butil/logging.h"
#include "butil/sys_byteorder.h"                       // butil::ByteSwap
#include "butil/strings/string_number_conversions.h"   // StringToUint
#include "butil/third_party/murmurhash3/murmurhash3.h" // MurmurHash3_x64_128
#include "brpc/load_balancer.h"                        // default_weight_of_wlb
#include "brpc/server_id.h"

namespace brpc {
namespace policy {

// Helpers shared by weighted consistent hashing(c_maglev and c_hrw).

// Get weight from tag of the server as wrr/wr do: an empty, invalid or zero
// weight falls back to -default_weight_of_wlb. The only difference is that an
// empty tag means 1 when the flag is not set, so that servers without weights
// can be used directly.
// Returns false if the server should not be added.
inline bool GetHashingWeight(const ServerId& server, uint32_t* weight) {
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

struct ServerHash {
    uint64_t h1;
    uint64_t h2;
};

// Hash the address only. If the weight was hashed as well, changing it would
// remap all keys of the server.
inline ServerHash HashServerAddress(const butil::EndPoint& addr) {
    const butil::EndPointStr str = butil::endpoint2str(addr);
    const char* data = str.c_str();
    const size_t len = strlen(data);
#if !defined(ARCH_CPU_LITTLE_ENDIAN)
    // MurmurHash3 reads complete 16-byte blocks as native integers. Swap them
    // so that clients of different byte orders get the same hash.
    std::string swapped(data, len);
    for (size_t i = 0; i < len / 16 * 2; ++i) {
        uint64_t block;
        memcpy(&block, &swapped[i * 8], 8);
        block = butil::ByteSwap(block);
        memcpy(&swapped[i * 8], &block, 8);
    }
    data = swapped.data();
#endif
    ServerHash hash;
    butil::MurmurHash3_x64_128(data, len, 0, &hash);
    return hash;
}

// Servers can't be told apart by address if they have no address, e.g. the
// sub channels of SelectiveChannel, which are all 0.0.0.0:0. Reject them
// rather than routing traffic incorrectly.
inline bool HasIdentifiableAddress(const butil::EndPoint& addr) {
    if (addr.ip == butil::IP_ANY && addr.port == 0) {
        LOG(ERROR) << "c_maglev and c_hrw identify servers by address, which "
                      "don't support servers without one, e.g. sub channels of "
                      "SelectiveChannel";
        return false;
    }
    return true;
}

// The draw of weighted rendezvous hashing, the largest one wins.
inline double RendezvousDraw(uint64_t hash, uint32_t weight) {
    // Map the highest 53 bits, precision of double, into (0,1).
    return log(((hash >> 11) + 0.5) / (1ULL << 53)) / weight;
}

}  // namespace policy
}  // namespace brpc

#endif  // BRPC_POLICY_WEIGHTED_HASHING_H
