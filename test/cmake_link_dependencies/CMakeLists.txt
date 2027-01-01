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

if(BRPC_PROTOBUF_CONFIG_CHECK)
    include(CompileProto)
    compile_proto(proto_headers proto_sources "${CMAKE_CURRENT_BINARY_DIR}"
        "${PROJECT_SOURCE_DIR}/src" "brpc/options.proto")
    add_library(cmake_protobuf_config_probe OBJECT ${proto_headers} ${proto_sources})
    target_include_directories(cmake_protobuf_config_probe PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(cmake_protobuf_config_probe PRIVATE brpc_build_config)
    return()
endif()

add_executable(cmake_bundle_link_check consumer.cpp)
# Do not add DYNAMIC_LIB here: that would hide missing bundle dependencies.
target_link_libraries(cmake_bundle_link_check PRIVATE brpc-static)
add_executable(cmake_logging_link_check logging.cpp)
target_link_libraries(cmake_logging_link_check PRIVATE brpc-static)
add_executable(cmake_leveldb_link_check leveldb.cpp)
target_link_libraries(cmake_leveldb_link_check PRIVATE brpc_leveldb)

set(brpc_shared_library)
if(TARGET brpc-shared)
    set(brpc_shared_library $<TARGET_FILE:brpc-shared>)
endif()

add_custom_target(cmake_link_checks
    COMMAND ${CMAKE_COMMAND}
        -DPKGCONFIG_FILE=${PROJECT_BINARY_DIR}/brpc.pc
        -DWITH_GLOG=${WITH_GLOG} -DWITH_THRIFT=${WITH_THRIFT}
        -DWITH_SNAPPY=${WITH_SNAPPY} -DWITH_RDMA=${WITH_RDMA}
        -DWITH_MESALINK=${WITH_MESALINK}
        -DWITH_GOOGLE_CRC32C=${WITH_GOOGLE_CRC32C}
        "-DCRC32C_LIB=${CRC32C_LIB}"
        "-DCMAKE_SYSROOT=${CMAKE_SYSROOT}"
        "-DCMAKE_SYSROOT_LINK=${CMAKE_SYSROOT_LINK}"
        "-DCMAKE_SYSROOT_COMPILE=${CMAKE_SYSROOT_COMPILE}"
        "-DCMAKE_OSX_SYSROOT=${CMAKE_OSX_SYSROOT}"
        "-DBRPC_STATIC_LIBRARY=$<TARGET_FILE:brpc-static>"
        "-DBRPC_SHARED_LIBRARY=${brpc_shared_library}"
        "-DCMAKE_NM=${CMAKE_NM}"
        "-DCMAKE_CXX_COMPILER_NM=${CMAKE_CXX_COMPILER_NM}"
        "-DCMAKE_STATIC_LIBRARY_SUFFIX=${CMAKE_STATIC_LIBRARY_SUFFIX}"
        "-DCMAKE_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
        "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
        "-DCMAKE_AR=${CMAKE_AR}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/check_pkgconfig.cmake
    COMMAND $<TARGET_FILE:cmake_bundle_link_check>
    COMMAND $<TARGET_FILE:cmake_logging_link_check>
    COMMAND $<TARGET_FILE:cmake_leveldb_link_check>
    DEPENDS cmake_bundle_link_check cmake_logging_link_check cmake_leveldb_link_check
    VERBATIM)

if(TARGET protobuf::protoc AND NOT CMAKE_CROSSCOMPILING)
    add_custom_target(cmake_protobuf_config_check
        COMMAND "${CMAKE_CTEST_COMMAND}" --build-and-test
            "${CMAKE_CURRENT_SOURCE_DIR}/protobuf_config"
            "${CMAKE_CURRENT_BINARY_DIR}/protobuf_config"
            --build-generator "${CMAKE_GENERATOR}"
            --build-target cmake_protobuf_config_probe
            --build-options
                "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
                "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
                "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
                "-DCMAKE_PREFIX_PATH=${CMAKE_PREFIX_PATH}"
                "-DBRPC_TEST_PROTOC=$<TARGET_FILE:protobuf::protoc>"
                "-DBRPC_TEST_PROTOBUF_INCLUDES=$<TARGET_PROPERTY:protobuf::libprotobuf,INTERFACE_INCLUDE_DIRECTORIES>"
                "-DBRPC_TEST_PROTOBUF_VERSION=${Protobuf_VERSION}"
        VERBATIM)
    add_dependencies(cmake_link_checks cmake_protobuf_config_check)
endif()
