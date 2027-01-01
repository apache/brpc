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


#ifndef BRPC_POLICY_BALANCER_WEIGHT_TAG_H
#define BRPC_POLICY_BALANCER_WEIGHT_TAG_H

#include <stdint.h>
#include <string>

namespace brpc {
namespace policy {

// Parse a positive weight from a ServerId tag.
// When the tag is missing or not a positive integer and
// FLAGS_default_weight_of_wlb is positive, that flag is used instead.
// Returns false when the tag is invalid and the flag is not positive.
bool ParseWeightFromTag(const std::string& tag, uint32_t* weight);

}  // namespace policy
}  // namespace brpc

#endif  // BRPC_POLICY_BALANCER_WEIGHT_TAG_H
