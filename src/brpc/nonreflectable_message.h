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

#ifndef BRPC_NONREFLECTABLE_MESSAGE_H
#define BRPC_NONREFLECTABLE_MESSAGE_H

#include <cstdlib>
#include <google/protobuf/generated_message_reflection.h>
#include <google/protobuf/message.h>

#include "brpc/pb_compat.h"
#include "butil/logging.h"

namespace brpc {

class NonreflectableMessageBase : public ::google::protobuf::Message {
public:
    virtual bool CopyFromSameType(const ::google::protobuf::Message& other) = 0;
};

//
// In bRPC, some non-Protobuf based protocol messages are also designed to implement
// Protobuf Message interfaces, to provide a unified protocol message.
// The API of Protobuf Message changes frequently, and these non-Protobuf based protocol
// messages do not rely on the reflection functionality of Protobuf.
//
// NonreflectableMessage is designed to isolate upstream API changes and
// provides basic implementations to simplify the adaptation process.
//
// Function implementations are kept order with the upstream,
// and use only #if version_check #endif, to make maintenance easier.
//
template <typename T>
class NonreflectableMessage : public NonreflectableMessageBase {
public:
    inline NonreflectableMessage() = default;
    inline NonreflectableMessage(const NonreflectableMessage&) : NonreflectableMessage() {}
    inline NonreflectableMessage& operator=(const NonreflectableMessage& other) {
        CopyFrom(other);
        return *this;
    }
    inline NonreflectableMessage& operator=(const T& other) {
        CopyFrom(other);
        return *this;
    }

#if GOOGLE_PROTOBUF_VERSION >= 7037000
    using ClassData = ::google::protobuf::internal::ClassData;
#elif GOOGLE_PROTOBUF_VERSION >= 5029000
    using ClassData = ::google::protobuf::internal::ClassData;
    using ClassDataFull = ::google::protobuf::internal::ClassDataFull;
#elif GOOGLE_PROTOBUF_VERSION >= 5026000
    using ClassData = ::google::protobuf::Message::ClassData;
    using ClassDataFull = ::google::protobuf::Message::ClassDataFull;
#endif

#if GOOGLE_PROTOBUF_VERSION >= 5026000
    const ClassData* GetClassData() const override {
#    if GOOGLE_PROTOBUF_VERSION >= 7037000
        return NonreflectableMessageGlobals::value.base.GetClassData();
#    elif GOOGLE_PROTOBUF_VERSION >= 5027000
        return _class_data_.base();
#    else
        return nullptr;
#    endif
    }
#endif

#if GOOGLE_PROTOBUF_VERSION < 3019000
    Message* New() const override {
        return new T();
    }
#endif

#if GOOGLE_PROTOBUF_VERSION >= 3000000 && GOOGLE_PROTOBUF_VERSION < 5029000
    Message* New(::google::protobuf::Arena* arena) const override {
        return ::google::protobuf::Arena::Create<T>(arena);
    }
#endif

    void CopyFrom(const ::google::protobuf::Message& other) PB_321_OVERRIDE {
        if (&other == this) {
            return;
        }
        Clear();
        MergeFrom(other);
    }

    inline void CopyFrom(const NonreflectableMessage& other) {
        if (&other == this) {
            return;
        }
        Clear();
        MergeFrom(other);
    }

    bool CopyFromSameType(const ::google::protobuf::Message& other) override {
        if (&other == this) {
            return true;
        }
        if (other.GetDescriptor() != descriptor()) {
            return false;
        }
        Clear();
        MergeFrom(static_cast<const T&>(other));
        return true;
    }

    void MergeFrom(const ::google::protobuf::Message& other) PB_526_OVERRIDE {
        if (&other == this) {
            return;
        }

        // Cross-type merging is meaningless, call implementation of subclass
#if GOOGLE_PROTOBUF_VERSION >= 3007000
        const T* same_type_other = ::google::protobuf::DynamicCastToGenerated<T>(&other);
#elif GOOGLE_PROTOBUF_VERSION >= 3000000
        const T* same_type_other = ::google::protobuf::internal::DynamicCastToGenerated<const T>(&other);
#endif // GOOGLE_PROTOBUF_VERSION
        if (same_type_other != nullptr) {
            MergeFrom(*same_type_other);
        } else {
            Message::MergeFrom(other);
        }
    }

    virtual void MergeFrom(const T&) = 0;

#if GOOGLE_PROTOBUF_VERSION > 3019000 && GOOGLE_PROTOBUF_VERSION < 5026000
    // Unsupported by default.
    std::string InitializationErrorString() const override {
        return "unknown error";
    }
#endif

#if GOOGLE_PROTOBUF_VERSION < 3019000
    // Unsupported by default.
    void DiscardUnknownFields() override {}
#endif

#if GOOGLE_PROTOBUF_VERSION >= 3004000 && GOOGLE_PROTOBUF_VERSION < 5026000
    // Unsupported by default.
    size_t SpaceUsedLong() const override {
        return 0;
    }
#endif

    // Unsupported by default.
    ::std::string GetTypeName() const PB_526_OVERRIDE {
        return {};
    }

    void Clear() override {}

#if GOOGLE_PROTOBUF_VERSION < 3010000
    bool MergePartialFromCodedStream(::google::protobuf::io::CodedInputStream*) override {
        return true;
    }
#endif

    // Quickly check if all required fields have values set.
    // Unsupported by default.
    bool IsInitialized() const PB_527_OVERRIDE {
        return true;
    }

#if GOOGLE_PROTOBUF_VERSION >= 3010000 && GOOGLE_PROTOBUF_VERSION <= 5026000
    const char* _InternalParse(
            const char* ptr, ::google::protobuf::internal::ParseContext*) override {
        return ptr;
    }
#endif

    // Size of bytes after serialization.
#if GOOGLE_PROTOBUF_VERSION < 3004000
    virtual size_t ByteSizeLong() const {
        return 0;
    }

    int ByteSize() const override {
        return static_cast<int>(ByteSizeLong());
    }
#else
    size_t ByteSizeLong() const override {
        return 0;
    }
#endif

#if GOOGLE_PROTOBUF_VERSION >= 3007000 && GOOGLE_PROTOBUF_VERSION < 3010000
    void SerializeWithCachedSizes(::google::protobuf::io::CodedOutputStream*) const override {}
#endif

#if GOOGLE_PROTOBUF_VERSION >= 3010000 && GOOGLE_PROTOBUF_VERSION < 3011000
    uint8_t* InternalSerializeWithCachedSizesToArray(
            uint8_t* ptr, ::google::protobuf::io::EpsCopyOutputStream*) const override {
        return ptr;
    }
#endif

#if GOOGLE_PROTOBUF_VERSION >= 3011000
    uint8_t* _InternalSerialize(
            uint8_t* ptr, ::google::protobuf::io::EpsCopyOutputStream*) const override {
        return ptr;
    }
#endif

#if GOOGLE_PROTOBUF_VERSION < 4025000
    // Unnecessary for Nonreflectable message.
    int GetCachedSize() const override {
        return 0;
    }
#endif

#if GOOGLE_PROTOBUF_VERSION < 4025000
    // Unnecessary for Nonreflectable message.
    void SetCachedSize(int) const override {}
#endif

public:
    // Only can be used to determine whether the Types are the same.
    ::google::protobuf::Metadata GetMetadata() const PB_527_OVERRIDE {
        ::google::protobuf::Metadata metadata{};
        // can only be used to
        metadata.descriptor = reinterpret_cast<const ::google::protobuf::Descriptor*>(&default_instance());
        metadata.reflection = reinterpret_cast<const ::google::protobuf::Reflection*>(&default_instance());
        return metadata;
    }

    // Only can be used to determine whether the Types are the same.
    inline static const ::google::protobuf::Descriptor* descriptor() noexcept {
        return default_instance().GetMetadata().descriptor;
    }

    inline static const T& default_instance() noexcept {
#if GOOGLE_PROTOBUF_VERSION >= 7037000
        return NonreflectableMessageGlobals::value.instance;
#else
        return _instance;
#endif
    }

private:
#if GOOGLE_PROTOBUF_VERSION < 7037000
    static T _instance;
#endif

#if GOOGLE_PROTOBUF_VERSION >= 5029000
    static void* PlacementNew_(const void*, void* mem,
                               ::google::protobuf::Arena* arena) {
        T* message = ::new (mem) T();
        if (arena != nullptr) {
            arena->OwnDestructor(message);
        }
        return message;
    }
#endif

#if GOOGLE_PROTOBUF_VERSION >= 7037000
    struct NonreflectableMessageGlobals;
#elif GOOGLE_PROTOBUF_VERSION >= 5027000
    struct NonreflectableMessageClassData : ClassDataFull {
        constexpr NonreflectableMessageClassData()
                : ClassDataFull(
#    if GOOGLE_PROTOBUF_VERSION >= 7034000
                        ClassData{
                                &_instance, // prototype
                                nullptr,    // tc_table
                                nullptr,    // is_initialized
                                nullptr,    // merge_to_from
                                ::google::protobuf::internal::MessageCreator(
                                        &NonreflectableMessage::PlacementNew_,
                                        sizeof(T),
                                        static_cast<uint8_t>(alignof(T))), // message_creator
                                0,     // cached_size_offset
                                false, // is_lite
                        },
                        nullptr, // descriptor_methods
                        nullptr, // descriptor_table
                        nullptr  // get_metadata_tracker
#    elif GOOGLE_PROTOBUF_VERSION >= 5029000
                        ClassData{
                                &_instance, // prototype
                                nullptr,    // tc_table
                                nullptr,    // on_demand_register_arena_dtor
                                nullptr,    // is_initialized
                                nullptr,    // merge_to_from
                                ::google::protobuf::internal::MessageCreator(
                                        &NonreflectableMessage::PlacementNew_,
                                        sizeof(T),
                                        static_cast<uint8_t>(alignof(T))), // message_creator
                                0,     // cached_size_offset
                                false, // is_lite
                        },
                        nullptr, // descriptor_methods
                        nullptr, // descriptor_table
                        nullptr  // get_metadata_tracker
#    elif GOOGLE_PROTOBUF_VERSION >= 5028000
                        ClassData{
                                &_instance, // prototype
                                nullptr,    // tc_table
                                nullptr,    // on_demand_register_arena_dtor
                                nullptr,    // is_initialized
                                nullptr,    // merge_to_from
                                0,          // cached_size_offset
                                false,      // is_lite
                        },
                        nullptr, // descriptor_methods
                        nullptr, // descriptor_table
                        nullptr  // get_metadata_tracker
#    else
                        ClassData{
                                nullptr, // tc_table
                                nullptr, // on_demand_register_arena_dtor
                                nullptr, // is_initialized
                                0,       // cached_size_offset
                                false,   // is_lite
                        },
                        nullptr, // merge_to_from
                        nullptr, // descriptor_methods
                        nullptr, // descriptor_table
                        nullptr  // get_metadata_tracker
#    endif
                ) {
            // Only can be used to determine whether the Types are the same.
#    if GOOGLE_PROTOBUF_VERSION >= 7035000
            set_descriptor(NonreflectableMessage<T>::default_instance().GetMetadata().descriptor);
            set_reflection(NonreflectableMessage<T>::default_instance().GetMetadata().reflection);
#    else
            descriptor = NonreflectableMessage<T>::default_instance().GetMetadata().descriptor;
            reflection = NonreflectableMessage<T>::default_instance().GetMetadata().reflection;
#    endif
        }
    };

    static const NonreflectableMessageClassData _class_data_;
#endif
};

#if GOOGLE_PROTOBUF_VERSION >= 7037000
template <typename T>
struct NonreflectableMessage<T>::NonreflectableMessageGlobals {
    using ReflectionData = ::google::protobuf::internal::ReflectionData;
    using MessageGlobalsBase = ::google::protobuf::internal::MessageGlobalsBase;
    static const ::google::protobuf::internal::DescriptorMethods* descriptor_methods() {
        using namespace ::google::protobuf;
        static const ::google::protobuf::internal::DescriptorMethods methods{
            [](const ClassData*) -> absl::string_view { return {}; },
            [](const MessageLite&) { return std::string{}; },
            [](const ClassData*) -> const ::google::protobuf::internal::TcParseTableBase* {
                LOG(FATAL) << "Cannot parse a non-reflectable bRPC message as Protobuf";
                std::abort();
            },
            [](const MessageLite&) -> size_t { return sizeof(T); },
            [](const MessageLite&) { return std::string("Non-reflectable bRPC message"); },
            [](const ::google::protobuf::internal::LazyField&) {
                LOG(FATAL) << "Non-reflectable bRPC messages do not support Protobuf lazy fields";
                std::abort();
            },
        };
        return &methods;
    }

    NonreflectableMessageGlobals()
        : base(ClassData{
              nullptr, // is_initialized
              [](::google::protobuf::MessageLite& to, const ::google::protobuf::MessageLite& from) {
                  static_cast<NonreflectableMessage&>(to).MergeFrom(static_cast<const T&>(from));
              },
              ::google::protobuf::internal::MessageCreator(
                  &NonreflectableMessage::PlacementNew_, sizeof(T), static_cast<uint8_t>(alignof(T))),
              0, // cached_size_offset
              &reflection_data,
          }) {
        static_assert(alignof(T) <= ::google::protobuf::internal::kMaxMessageAlignment,
                      "Message alignment must preserve Protobuf's default-instance offset");
        // There is no generated parse table after the default instance.
        base.class_data.is_dynamic = true;
        const auto metadata = instance.GetMetadata();
        reflection_data.descriptor = metadata.descriptor;
        reflection_data.reflection = metadata.reflection;
    }

    MessageGlobalsBase base;
    // Protobuf locates the default instance at a fixed offset from the base.
    alignas(::google::protobuf::internal::kMaxMessageAlignment) T instance;
    ReflectionData reflection_data{descriptor_methods(), nullptr, nullptr};
    static NonreflectableMessageGlobals value;
};

template <typename T>
typename NonreflectableMessage<T>::NonreflectableMessageGlobals
    NonreflectableMessage<T>::NonreflectableMessageGlobals::value;
#else
#if GOOGLE_PROTOBUF_VERSION >= 5027000
template <typename T>
const typename NonreflectableMessage<T>::NonreflectableMessageClassData NonreflectableMessage<T>::_class_data_;
#endif

template <typename T>
T NonreflectableMessage<T>::_instance;
#endif

} // namespace brpc

#endif // BRPC_NONREFLECTABLE_MESSAGE_H
