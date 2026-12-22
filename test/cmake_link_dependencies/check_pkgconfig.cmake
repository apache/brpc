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
file(READ "${PKGCONFIG_FILE}" metadata)
if(NOT metadata MATCHES "\nLibs.private: ([^\n]*)")
    message(FATAL_ERROR "Missing private dependency metadata")
endif()
separate_arguments(libraries UNIX_COMMAND "${CMAKE_MATCH_1}")
foreach(required -lprotoc -lleveldb -lgflags -lprotobuf -lcrypto -lz -ldl)
    if(NOT required IN_LIST libraries)
        message(FATAL_ERROR "Missing ${required} in Libs.private")
    endif()
endforeach()

function(require_order consumer provider)
    list(FIND libraries "${consumer}" consumer_index)
    list(FIND libraries "${provider}" provider_index)
    if(NOT consumer_index EQUAL -1 AND NOT provider_index EQUAL -1 AND
       NOT consumer_index LESS provider_index)
        message(FATAL_ERROR "${consumer} must precede ${provider}: ${libraries}")
    endif()
endfunction()

function(require_optional option library)
    list(FIND libraries "${library}" index)
    if(${option})
        if(index EQUAL -1)
            message(FATAL_ERROR "${option} requires ${library}")
        endif()
    elseif(NOT index EQUAL -1)
        message(FATAL_ERROR "${option}=OFF must not require ${library}")
    endif()
endfunction()

require_optional(WITH_GOOGLE_CRC32C -lcrc32c)
if(WITH_GOOGLE_CRC32C)
    get_filename_component(crc32c_lib_dir "${CRC32C_LIB}" DIRECTORY)
    set(expected_crc32c_dir "${crc32c_lib_dir}")
    foreach(sysroot IN ITEMS "${CMAKE_SYSROOT_LINK}" "${CMAKE_SYSROOT}"
            "${CMAKE_SYSROOT_COMPILE}" "${CMAKE_OSX_SYSROOT}")
        if(IS_ABSOLUTE "${sysroot}")
            get_filename_component(sysroot "${sysroot}" ABSOLUTE)
            string(REGEX REPLACE "/+$" "" sysroot "${sysroot}")
            string(FIND "${crc32c_lib_dir}/" "${sysroot}/" prefix_index)
            if(prefix_index EQUAL 0)
                string(LENGTH "${sysroot}" sysroot_length)
                string(SUBSTRING "${crc32c_lib_dir}" ${sysroot_length} -1 expected_crc32c_dir)
                if(NOT expected_crc32c_dir)
                    set(expected_crc32c_dir "/")
                endif()
                break()
            endif()
        endif()
    endforeach()
    if(NOT "-L${expected_crc32c_dir}" IN_LIST libraries)
        message(FATAL_ERROR "Missing -L${expected_crc32c_dir} in Libs.private: ${libraries}")
    endif()
    if(NOT expected_crc32c_dir STREQUAL crc32c_lib_dir AND "-L${crc32c_lib_dir}" IN_LIST libraries)
        message(FATAL_ERROR "Google CRC32C leaked its build-machine path into Libs.private")
    endif()
    require_order("-L${expected_crc32c_dir}" -lcrc32c)
endif()

include("${CMAKE_CURRENT_LIST_DIR}/../../example/cmake/BrpcExample.cmake")
if(BRPC_STATIC_LIBRARY)
    brpc_example_find_crc32c("${BRPC_STATIC_LIBRARY}" detected_crc32c_lib)
    if(WITH_GOOGLE_CRC32C)
        if(NOT detected_crc32c_lib STREQUAL CRC32C_LIB)
            message(FATAL_ERROR "Example did not detect the static archive's CRC32C dependency")
        endif()
        # Use the explicit dependency even if auto-detection would fail.
        function(check_explicit_crc32c)
            set(CRC32C_LIB CRC32C_LIB-NOTFOUND)
            set(CMAKE_FIND_ROOT_PATH "${CMAKE_CURRENT_BINARY_DIR}/no-crc32c")
            set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
            set(BRPC_EXTRA_LIBRARIES "other_lib;${ARGN}")
            brpc_example_find_crc32c("${BRPC_STATIC_LIBRARY}" detected_crc32c_lib ${BRPC_EXTRA_LIBRARIES})
            if(detected_crc32c_lib OR CRC32C_LIB)
                message(FATAL_ERROR "Example searched for an already supplied CRC32C dependency")
            endif()
        endfunction()
        check_explicit_crc32c("${CRC32C_LIB}")
    elseif(detected_crc32c_lib)
        message(FATAL_ERROR "Example selected CRC32C for an archive using the built-in backend")
    endif()
endif()
if(BRPC_SHARED_LIBRARY)
    brpc_example_find_crc32c("${BRPC_SHARED_LIBRARY}" detected_crc32c_lib)
    if(detected_crc32c_lib)
        message(FATAL_ERROR "Example added a direct CRC32C dependency for shared bRPC")
    endif()
endif()

if(APPLE AND CMAKE_CXX_COMPILER AND CMAKE_AR)
    function(check_universal_crc32c)
        set(fixture "${CMAKE_CURRENT_BINARY_DIR}/crc32c-slices")
        file(MAKE_DIRECTORY "${fixture}")
        file(WRITE "${fixture}/checksum.cpp" [=[
namespace crc32c {
unsigned Extend(unsigned);
#ifdef __arm64__
unsigned Extend(unsigned value) { return value; }
#endif
}
unsigned checksum(unsigned value) { return crc32c::Extend(value); }
]=])
        foreach(arch arm64 x86_64)
            execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -arch ${arch}
                -c "${fixture}/checksum.cpp" -o "${fixture}/${arch}.o"
                RESULT_VARIABLE result)
            if(NOT result STREQUAL "0")
                message(FATAL_ERROR "Failed to compile CRC32C test object for ${arch}: ${result}")
            endif()
            execute_process(COMMAND "${CMAKE_AR}" rcs "${fixture}/${arch}.a" "${fixture}/${arch}.o"
                RESULT_VARIABLE result)
            if(NOT result STREQUAL "0")
                message(FATAL_ERROR "Failed to create CRC32C test archive for ${arch}: ${result}")
            endif()
        endforeach()
        set(archive "${fixture}/libbrpc.a")
        execute_process(COMMAND xcrun lipo -create "${fixture}/arm64.a" "${fixture}/x86_64.a"
            -output "${archive}" RESULT_VARIABLE result)
        if(NOT result STREQUAL "0")
            message(FATAL_ERROR "Failed to create universal CRC32C test archive: ${result}")
        endif()

        # Use a fixture rather than a system CRC32C library. An untyped
        # command-line cache entry can take precedence over a local variable.
        set(CRC32C_LIB "${fixture}/arm64.a" CACHE FILEPATH "CRC32C test fixture" FORCE)
        set(CMAKE_OSX_ARCHITECTURES arm64)
        brpc_example_find_crc32c("${archive}" detected_crc32c_lib)
        if(detected_crc32c_lib)
            message(FATAL_ERROR "Example detected a CRC32C dependency from an unused slice")
        endif()
        foreach(archs IN ITEMS "x86_64" "arm64;x86_64")
            set(CMAKE_OSX_ARCHITECTURES "${archs}")
            brpc_example_find_crc32c("${archive}" detected_crc32c_lib)
            if(NOT detected_crc32c_lib STREQUAL CRC32C_LIB)
                message(FATAL_ERROR "Example missed the CRC32C dependency for ${archs}")
            endif()
        endforeach()
    endfunction()
    check_universal_crc32c()
endif()

require_optional(WITH_GLOG -lglog)
require_optional(WITH_THRIFT -lthrift)
# Snappy can also be a dependency of the selected LevelDB package.
if(WITH_SNAPPY AND NOT "-lsnappy" IN_LIST libraries)
    message(FATAL_ERROR "WITH_SNAPPY requires -lsnappy")
endif()
require_optional(WITH_RDMA -libverbs)
require_optional(WITH_MESALINK -lmesalink)
require_order(-lglog -lgflags)
require_order(-lprotoc -lprotobuf)
require_order(-lleveldb -lsnappy)
require_order(-lssl -lcrypto)
require_order(-lmesalink -lcrypto)
require_order(-lssl -lz)
require_order(-lcrypto -lz)
require_order(-lprotobuf -lz)
require_order(-lthrift -lssl)
require_order(-labsl_stacktrace -lunwind)
require_order(-labsl_malloc_internal -labsl_base)
require_order(-labsl_base -labsl_spinlock_wait)
require_order(-labsl_base -labsl_raw_logging_internal)
require_order(-lunwind-x86_64 -lunwind)
require_order(-lunwind -ldl)
