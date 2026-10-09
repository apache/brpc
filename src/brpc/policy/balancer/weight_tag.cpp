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


#include "butil/logging.h"
#include "butil/strings/string_number_conversions.h"
#include "brpc/load_balancer.h"
#include "brpc/policy/balancer/weight_tag.h"

namespace brpc {
namespace policy {

bool ParseWeightFromTag(const std::string& tag, uint32_t* weight) {
    uint32_t parsed = 0;
    if (butil::StringToUint(tag, &parsed) && parsed > 0) {
        *weight = parsed;
        return true;
    }
    if (FLAGS_default_weight_of_wlb > 0) {
        LOG(WARNING) << "Invalid weight is set: " << tag
                     << ". Now, 'weight' has been set to 'FLAGS_default_weight_of_wlb' by default.";
        *weight = FLAGS_default_weight_of_wlb;
        return true;
    }
    LOG(ERROR) << "Invalid weight is set: " << tag;
    return false;
}

}  // namespace policy
}  // namespace brpc
