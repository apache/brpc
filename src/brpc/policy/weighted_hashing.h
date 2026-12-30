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
#include <vector>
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
inline bool GetHashingWeight(const std::string& tag, uint32_t* weight) {
    if (butil::StringToUint(tag, weight) && *weight > 0) {
        return true;
    }
    if (FLAGS_default_weight_of_wlb > 0) {
        LOG(WARNING) << "Invalid weight=`" << tag << "', use "
                     << FLAGS_default_weight_of_wlb << " instead";
        *weight = FLAGS_default_weight_of_wlb;
        return true;
    }
    if (tag.empty()) {
        *weight = 1;
        return true;
    }
    LOG(ERROR) << "Invalid weight=`" << tag << "'";
    return false;
}

struct ServerHash {
    uint64_t h1;
    uint64_t h2;
};

inline ServerHash HashServerKey(const char* data, size_t len) {
    // MurmurHash3 reads complete 16-byte blocks as uint64_t, copy into an
    // aligned buffer to avoid unaligned loads.
    std::vector<uint64_t> buf(len / sizeof(uint64_t) + 1);
    memcpy(buf.data(), data, len);
#if !defined(ARCH_CPU_LITTLE_ENDIAN)
    // The blocks are read as native integers. Swap them so that clients of
    // different byte orders get the same hash.
    for (size_t i = 0; i < len / 16 * 2; ++i) {
        buf[i] = butil::ByteSwap(buf[i]);
    }
#endif
    ServerHash hash;
    butil::MurmurHash3_x64_128(buf.data(), len, 0, &hash);
    return hash;
}

// The weight must not be hashed, otherwise changing it would remap all keys of
// the server.
inline ServerHash HashServerAddress(const butil::EndPoint& addr) {
    const butil::EndPointStr str = butil::endpoint2str(addr);
    return HashServerKey(str.c_str(), strlen(str.c_str()));
}

// Servers without address, e.g. sub channels of SelectiveChannel which are all
// 0.0.0.0:0, can't be told apart by address. Their tags must be "weight@name"
// and they're identified by the unique name. The weight may be omitted.
inline bool HasNoAddress(const butil::EndPoint& addr) {
    return addr.ip == butil::IP_ANY && addr.port == 0;
}

// Get weight of the server and the hash identifying it.
// Returns false if the server should not be added.
inline bool GetHashingInfo(const ServerId& server, const butil::EndPoint& addr,
                           uint32_t* weight, ServerHash* hash) {
    if (!HasNoAddress(addr)) {
        *hash = HashServerAddress(addr);
        return GetHashingWeight(server.tag, weight);
    }
    const size_t pos = server.tag.find('@');
    if (pos == std::string::npos || pos + 1 == server.tag.size()) {
        LOG(ERROR) << "Server without address, e.g. sub channel of "
                      "SelectiveChannel, needs tag `weight@name\' in c_maglev "
                      "and c_hrw, got `" << server.tag << "\'";
        return false;
    }
    // The leading NUL distinguishes names from addresses.
    std::string key(1, '\0');
    key.append(server.tag, pos + 1, std::string::npos);
    *hash = HashServerKey(key.data(), key.size());
    return GetHashingWeight(server.tag.substr(0, pos), weight);
}

// The draw of weighted rendezvous hashing, the largest one wins.
inline double RendezvousDraw(uint64_t hash, uint32_t weight) {
    // Map the highest 52 bits into (0,1). With 53 bits, adding 0.5 is rounded
    // and the largest value becomes 1.
    return log(((hash >> 12) + 0.5) / (1ULL << 52)) / weight;
}

}  // namespace policy
}  // namespace brpc

#endif  // BRPC_POLICY_WEIGHTED_HASHING_H
