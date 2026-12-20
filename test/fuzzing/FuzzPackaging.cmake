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

function(brpc_install_fuzzers)
    # Fully static executables have no ELF RPATH for cmake --install to rewrite.
    string(TOUPPER "${CMAKE_BUILD_TYPE}" _fuzz_config)
    set(_fuzz_link_flags ${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${_fuzz_config}}
        ${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_EXE_LINKER_FLAGS_${_fuzz_config}}
        ${LIB_FUZZING_ENGINE})
    # Only match standalone compiler flags. A -Wl,...,-static,... sequence
    # can switch back to dynamic linking after a single archive.
    if(NOT "${_fuzz_link_flags}" MATCHES "(^|[ ;])-static(-pie)?([ ;]|$)")
        # Keep build paths until installation. Legacy RPATH also applies
        # to dependencies of bundled shared libraries.
        set_target_properties(${ARGN} PROPERTIES INSTALL_RPATH "$ORIGIN/lib")
        foreach(target ${ARGN})
            target_link_options(${target} PRIVATE "-Wl,--disable-new-dtags")
        endforeach()
    endif()
    add_custom_target(brpc_fuzzers DEPENDS ${ARGN})
    install(TARGETS ${ARGN} RUNTIME DESTINATION .
            COMPONENT brpc_fuzzers EXCLUDE_FROM_ALL)
endfunction()
