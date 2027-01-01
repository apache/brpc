# Licensed to the Apache Software Foundation (ASF) under one
# or more contributor license agreements.  See the NOTICE file
# distributed with this work for additional information
# regarding copyright ownership.  The ASF licenses this file
# to you under the Apache License, Version 2.0 (the
# "License"); you may not use this file except in compliance
# with the License.  You may obtain a copy of the License at
#
#   http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing,
# software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
# KIND, either express or implied.  See the License for the
# specific language governing permissions and limitations
# under the License.

cmake_minimum_required(VERSION 3.16)
project(brpc_protobuf_config_check LANGUAGES C CXX)

find_path(protobuf_include google/protobuf/descriptor.proto
    PATHS ${BRPC_TEST_PROTOBUF_INCLUDES} NO_DEFAULT_PATH)
if(NOT protobuf_include)
    message(FATAL_ERROR "Protobuf test headers were not found")
endif()

set(package_include "${CMAKE_CURRENT_BINARY_DIR}/package/include")
file(COPY "${protobuf_include}/google/protobuf" DESTINATION "${package_include}/google")

set(GFLAGS_INCLUDE_PATH "${CMAKE_CURRENT_BINARY_DIR}/other/include")
file(WRITE "${GFLAGS_INCLUDE_PATH}/google/protobuf/descriptor.pb.h"
    "#error Selected headers from the wrong include directory\n")

set(Protobuf_DIR "${CMAKE_CURRENT_BINARY_DIR}/package")
file(WRITE "${Protobuf_DIR}/protobuf-config.cmake" "
add_executable(protobuf::protoc IMPORTED)
set_target_properties(protobuf::protoc PROPERTIES IMPORTED_LOCATION \"${BRPC_TEST_PROTOC}\")
add_library(protobuf::libprotobuf INTERFACE IMPORTED)
target_include_directories(protobuf::libprotobuf INTERFACE
    \"$<$<CONFIG:Debug>:${package_include}>\"
    \"$<$<NOT:$<CONFIG:Debug>>:${package_include}>\")
set(Protobuf_VERSION \"${BRPC_TEST_PROTOBUF_VERSION}\")
")

set(CMAKE_FIND_PACKAGE_PREFER_CONFIG ON)
set(BUILD_BRPC_TOOLS OFF)
set(BUILD_UNIT_TESTS OFF)
set(BRPC_PROTOBUF_CONFIG_CHECK ON)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../.." brpc)
