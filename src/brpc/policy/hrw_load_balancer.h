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


#ifndef BRPC_POLICY_HRW_LOAD_BALANCER_H
#define BRPC_POLICY_HRW_LOAD_BALANCER_H

#include "brpc/policy/weighted_hashing_load_balancer.h"

namespace brpc {
namespace policy {

// Weighted rendezvous hashing, also known as highest random weight(HRW).
// Each server draws ln(u) / weight for a request_code, where u in (0,1) is the
// hash of the request_code and the server, and the highest draw wins. This is
// what straw2 buckets of Ceph CRUSH do.
// Servers with same weight are grouped: the largest hash in a group is also
// the highest draw, so ln() is only computed once for each distinct weight.
class HRWLoadBalancer : public WeightedHashingLoadBalancer {
public:
    HRWLoadBalancer* New(const butil::StringPiece& params) const override;
    void Describe(std::ostream& os, const DescribeOptions&) override;

private:
    class Groups;

    Selector* NewSelector(std::vector<Server> servers) const override;
};

}  // namespace policy
}  // namespace brpc

#endif  // BRPC_POLICY_HRW_LOAD_BALANCER_H
