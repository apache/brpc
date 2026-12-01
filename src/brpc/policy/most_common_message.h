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


#ifndef BRPC_POLICY_MOST_COMMON_MESSAGE_H
#define BRPC_POLICY_MOST_COMMON_MESSAGE_H

#include "butil/object_pool.h"
#include "brpc/input_messenger.h"
#if BRPC_WITH_GDR
#include "butil/gpu/gpu_buf.h"
#endif


namespace brpc {
namespace policy {

// Try to use this message as the intermediate message between Parse() and
// Process() to maximize usage of ObjectPool<MostCommonMessage>, otherwise
// you have to new the messages or use a separate ObjectPool (which is likely
// to waste more memory)
struct BAIDU_CACHELINE_ALIGNMENT MostCommonMessage : public InputMessageBase {
    butil::IOBuf meta;
    butil::IOBuf payload;
#if BRPC_WITH_GDR
    // GDR path: device bytes that bypass parsing (the device attachment of
    // this request/response). A borrowed view over the endpoint's GDR pool
    // blocks; valid until the message is destroyed (i.e. until Done()).
    butil::GpuBuf device_payload;
#endif
    PipelinedInfo pi;

    inline static MostCommonMessage* Get() {
        return butil::get_object<MostCommonMessage>();
    }

    // @InputMessageBase
    void DestroyImpl() {
        meta.clear();
        payload.clear();
#if BRPC_WITH_GDR
        device_payload.clear();
#endif
        pi.reset();
        butil::return_object(this);
    }
};

}  // namespace policy
} // namespace brpc


#endif  // BRPC_POLICY_MOST_COMMON_MESSAGE_H
