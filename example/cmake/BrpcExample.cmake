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

include_guard(GLOBAL)

function(brpc_example_append_existing_dirs out_var)
    set(_dirs)
    foreach(_dir IN LISTS ARGN)
        if(_dir AND NOT _dir MATCHES "-NOTFOUND$")
            list(APPEND _dirs ${_dir})
        endif()
    endforeach()
    set(${out_var} ${_dirs} PARENT_SCOPE)
endfunction()

function(brpc_example_archive_needs_crc32c brpc_library out_var)
    set(${out_var} FALSE PARENT_SCOPE)
    set(_nm "${CMAKE_NM}")
    if(CMAKE_CXX_COMPILER_NM)
        set(_nm "${CMAKE_CXX_COMPILER_NM}")
    endif()
    execute_process(COMMAND "${_nm}" -P -g ${ARGN} "${brpc_library}"
        RESULT_VARIABLE _result OUTPUT_VARIABLE _symbols ERROR_VARIABLE _error)
    if(NOT _result STREQUAL "0")
        message(FATAL_ERROR "Cannot inspect ${brpc_library} for Google CRC32C: ${_result} ${_error}")
    endif()

    # Match the mangled ::crc32c::Extend symbol, not butil::crc32c::Extend.
    # Mach-O adds an extra leading underscore. The same slice can provide
    # the definition itself, in which case no external libcrc32c is needed.
    string(REGEX MATCHALL "(^|\n)_?_ZN6crc32c6ExtendE[^ \t\r\n]*[ \t]+U([ \t][^\r\n]*)?"
        _undefined "${_symbols}")
    foreach(_reference IN LISTS _undefined)
        string(REGEX REPLACE "^\n?([^ \t]+)[ \t]+U.*" "\\1" _symbol "${_reference}")
        if(NOT _symbols MATCHES "(^|\n)${_symbol}[ \t]+[TW]([ \t\r\n]|$)")
            set(${out_var} TRUE PARENT_SCOPE)
            return()
        endif()
    endforeach()
endfunction()

function(brpc_example_find_crc32c brpc_library out_var)
    set(${out_var} "" PARENT_SCOPE)
    get_filename_component(_brpc_library "${brpc_library}" REALPATH)
    get_filename_component(_suffix "${_brpc_library}" LAST_EXT)
    if(NOT _suffix STREQUAL CMAKE_STATIC_LIBRARY_SUFFIX)
        return()  # Shared bRPC already links its own dependencies.
    endif()

    # Optional arguments are explicit dependencies already linked by the caller.
    foreach(_library IN LISTS ARGN)
        get_filename_component(_name "${_library}" NAME)
        if(_library MATCHES "(^|::)crc32c$|^-lcrc32c$" OR
           _name MATCHES "^(lib)?crc32c\\.(a|so(\\.[0-9]+)*|([0-9]+\\.)*dylib|tbd|lib)$")
            return()
        endif()
    endforeach()

    # Inspect the selected archive, not this project's options or an unrelated
    # brpc.pc. Make-built archives may not ship any dependency metadata.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${brpc_library}")
    if(APPLE AND CMAKE_OSX_ARCHITECTURES)
        # By default nm can pick the host slice instead of the link architecture.
        foreach(_arch IN LISTS CMAKE_OSX_ARCHITECTURES)
            brpc_example_archive_needs_crc32c("${_brpc_library}" _needs_crc32c -arch "${_arch}")
            if(_needs_crc32c)
                break()
            endif()
        endforeach()
    else()
        brpc_example_archive_needs_crc32c("${_brpc_library}" _needs_crc32c)
    endif()
    if(_needs_crc32c)
        find_library(CRC32C_LIB NAMES crc32c)
        if(NOT CRC32C_LIB)
            message(FATAL_ERROR "${brpc_library} requires Google CRC32C (libcrc32c), but it was not found")
        endif()
        set(${out_var} "${CRC32C_LIB}" PARENT_SCOPE)
    endif()
endfunction()

macro(brpc_example_find_common_deps out_libs)
    # Locate an installed bundle through the caller's CMAKE_PREFIX_PATH.
    find_package(Threads REQUIRED)
    find_package(Protobuf REQUIRED)
    set(BRPC_EXAMPLE_CXX_STANDARD 14)
    set(_protobuf_absl_targets)
    if(Protobuf_VERSION VERSION_GREATER 4.21)
        # Protobuf 5+ exposes Abseil types from generated code and requires
        # C++17. Keep this list in sync with the top-level CMake build.
        set(BRPC_EXAMPLE_CXX_STANDARD 17)
        find_package(absl REQUIRED CONFIG)
        set(_protobuf_absl_targets
            absl::absl_check
            absl::absl_log
            absl::algorithm
            absl::base
            absl::bind_front
            absl::bits
            absl::btree
            absl::cleanup
            absl::cord
            absl::core_headers
            absl::debugging
            absl::die_if_null
            absl::dynamic_annotations
            absl::flags
            absl::flat_hash_map
            absl::flat_hash_set
            absl::function_ref
            absl::hash
            absl::layout
            absl::log_initialize
            absl::log_globals
            absl::log_severity
            absl::memory
            absl::node_hash_map
            absl::node_hash_set
            absl::random_distributions
            absl::random_random
            absl::span
            absl::status
            absl::statusor
            absl::strings
            absl::synchronization
            absl::time
            absl::type_traits
            absl::utility
            absl::variant
        )
    endif()

    # Search for libthrift* by best effort. If it is not found and brpc is
    # compiled with thrift protocol enabled, a link error would be reported.
    find_library(THRIFT_LIB NAMES thrift)
    if(NOT THRIFT_LIB)
        set(THRIFT_LIB "")
    endif()

    find_path(BRPC_INCLUDE_PATH NAMES brpc/server.h)
    if(LINK_SO)
        find_library(BRPC_LIB NAMES brpc)
    else()
        find_library(BRPC_LIB NAMES libbrpc.a brpc)
    endif()
    if((NOT BRPC_INCLUDE_PATH) OR (NOT BRPC_LIB))
        message(FATAL_ERROR "Fail to find brpc")
    endif()

    find_path(GFLAGS_INCLUDE_PATH gflags/gflags.h)
    find_library(GFLAGS_LIBRARY NAMES gflags libgflags)
    if((NOT GFLAGS_INCLUDE_PATH) OR (NOT GFLAGS_LIBRARY))
        message(FATAL_ERROR "Fail to find gflags")
    endif()

    find_path(LEVELDB_INCLUDE_PATH NAMES leveldb/db.h)
    find_library(LEVELDB_LIB NAMES leveldb)
    if((NOT LEVELDB_INCLUDE_PATH) OR (NOT LEVELDB_LIB))
        message(FATAL_ERROR "Fail to find leveldb")
    endif()

    brpc_example_find_crc32c("${BRPC_LIB}" _brpc_crc32c_lib)

    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND NOT OPENSSL_ROOT_DIR)
        set(OPENSSL_ROOT_DIR
            "/usr/local/opt/openssl"    # Homebrew installed OpenSSL
        )
    endif()

    find_package(OpenSSL REQUIRED)

    set(_common_libs
        Threads::Threads
        ${GFLAGS_LIBRARY}
        protobuf::libprotobuf
        ${_protobuf_absl_targets}
        ${LEVELDB_LIB}
        ${_brpc_crc32c_lib}
        ${OPENSSL_CRYPTO_LIBRARY}
        ${OPENSSL_SSL_LIBRARY}
        ${THRIFT_LIB}
        dl
    )

    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        set(_common_libs ${_common_libs}
            pthread
            "-framework CoreFoundation"
            "-framework CoreGraphics"
            "-framework CoreData"
            "-framework CoreText"
            "-framework Security"
            "-framework Foundation"
            "-Wl,-U,_MallocExtension_ReleaseFreeMemory"
            "-Wl,-U,_ProfilerStart"
            "-Wl,-U,_ProfilerStop"
            "-Wl,-U,__Z13GetStackTracePPvii"
            "-Wl,-U,_mallctl"
            "-Wl,-U,_malloc_stats_print"
        )
    endif()

    set(${out_libs} ${_common_libs})
endmacro()

function(brpc_example_configure_target target_name)
    brpc_example_append_existing_dirs(_include_dirs
        ${CMAKE_CURRENT_BINARY_DIR}
        ${BRPC_INCLUDE_PATH}
        ${GFLAGS_INCLUDE_PATH}
        ${LEVELDB_INCLUDE_PATH}
        ${OPENSSL_INCLUDE_DIR}
        ${GPERFTOOLS_INCLUDE_DIR}
        ${RDMA_INCLUDE_PATH}
        ${URMA_INCLUDE_PATH}
    )

    if(_include_dirs)
        target_include_directories(${target_name} PRIVATE ${_include_dirs})
    endif()

    if(NOT BRPC_EXAMPLE_CXX_STANDARD)
        set(BRPC_EXAMPLE_CXX_STANDARD 14)
    endif()
    target_compile_features(${target_name} PRIVATE
        cxx_std_${BRPC_EXAMPLE_CXX_STANDARD}
    )
    target_compile_definitions(${target_name} PRIVATE
        NDEBUG
        __const__=__unused__
    )
    target_compile_options(${target_name} PRIVATE
        -O2
        -pipe
        -W
        -Wall
        -Wno-unused-parameter
        -fPIC
        -fno-omit-frame-pointer
    )

    if(BRPC_EXAMPLE_ENABLE_CPU_PROFILER)
        target_compile_definitions(${target_name} PRIVATE BRPC_ENABLE_CPU_PROFILER)
    endif()

    if(BRPC_EXAMPLE_WITH_RDMA)
        target_compile_definitions(${target_name} PRIVATE BRPC_WITH_RDMA=1)
    endif()

    if(BRPC_EXAMPLE_WITH_URMA)
        target_compile_definitions(${target_name} PRIVATE BRPC_WITH_URMA=1)
    endif()

    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        include(CheckFunctionExists)
        check_function_exists(clock_gettime BRPC_EXAMPLE_HAVE_CLOCK_GETTIME)
        if(NOT BRPC_EXAMPLE_HAVE_CLOCK_GETTIME)
            target_compile_definitions(${target_name} PRIVATE NO_CLOCK_GETTIME_IN_MAC)
        endif()
    endif()
endfunction()
