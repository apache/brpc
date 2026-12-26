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
    if(CMAKE_CONFIGURATION_TYPES)
        set(_configs ${CMAKE_CONFIGURATION_TYPES})
    elseif(CMAKE_BUILD_TYPE)
        set(_configs "${CMAKE_BUILD_TYPE}")
    else()
        set(_configs NOCONFIG)
    endif()
    set(_rpath "")
    foreach(config IN LISTS _configs)
        string(TOUPPER "${config}" _config)
        set(_flags ${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${_config}}
            ${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_EXE_LINKER_FLAGS_${_config}}
            ${LIB_FUZZING_ENGINE})
        # A scoped -Wl,...,-static,... may switch back to dynamic linking.
        if("${_flags}" MATCHES "(^|[ ;])-static(-pie)?([ ;]|$)")
            continue()
        endif()
        if(CMAKE_CONFIGURATION_TYPES)
            list(APPEND _rpath "$<$<CONFIG:${config}>:$ORIGIN/lib>")
        else()
            set(_rpath "$ORIGIN/lib")
        endif()
    endforeach()
    # Legacy RPATH also applies to dependencies of bundled shared libraries.
    # Dependency discovery needs the build paths until the install step.
    set_target_properties(${ARGN} PROPERTIES
        BUILD_WITH_INSTALL_RPATH FALSE
        SKIP_BUILD_RPATH FALSE
        INSTALL_RPATH_USE_LINK_PATH FALSE
        INSTALL_RPATH "${_rpath}")
    foreach(target IN LISTS ARGN)
        target_link_options(${target} PRIVATE "-Wl,--disable-new-dtags")
    endforeach()
    add_custom_target(brpc_fuzzers DEPENDS ${ARGN})
    install(TARGETS ${ARGN} RUNTIME DESTINATION .
            COMPONENT brpc_fuzzers EXCLUDE_FROM_ALL)

    # Stage the build paths for the same configuration as the installed binaries.
    set(_paths "")
    foreach(target IN LISTS ARGN)
        string(APPEND _paths "$<TARGET_FILE:${target}>\n")
    endforeach()
    set(_manifest "${CMAKE_CURRENT_BINARY_DIR}/brpc-fuzzers-$<CONFIG>.txt")
    file(GENERATE OUTPUT "${_manifest}" CONTENT "${_paths}")
    install(FILES "${_manifest}" DESTINATION . RENAME brpc-fuzzers.txt
            COMPONENT brpc_fuzzers EXCLUDE_FROM_ALL)
endfunction()
