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


#ifndef BRPC_POLICY_MAGLEV_LOAD_BALANCER_H
#define BRPC_POLICY_MAGLEV_LOAD_BALANCER_H

#include "brpc/policy/weighted_hashing_load_balancer.h"

namespace brpc {
namespace policy {

// Weighted Maglev hashing("Maglev: A Fast and Reliable Software Network Load
// Balancer", Eisenbud et al., NSDI 2016).
// Servers take turns to fill a lookup table of prime size, a server with
// weight w takes w/max_weight as many turns as the heaviest one. Selection is
// a table lookup by request_code. The table is rebuilt when servers change.
class MaglevLoadBalancer : public WeightedHashingLoadBalancer {
public:
    MaglevLoadBalancer();
    MaglevLoadBalancer* New(const butil::StringPiece& params) const override;
    void Describe(std::ostream& os, const DescribeOptions&) override;

private:
    class Table;

    Selector* NewSelector(std::vector<Server> servers) const override;
    bool SetParameters(const butil::StringPiece& params);

    uint32_t _table_size;
};

}  // namespace policy
}  // namespace brpc

#endif  // BRPC_POLICY_MAGLEV_LOAD_BALANCER_H
