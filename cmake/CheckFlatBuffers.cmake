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

# Early 2.0 releases do not emit a version assertion in generated C++.
function(check_flatbuffers_version)
    if(NOT EXISTS "${FLATBUFFERS_INCLUDE_DIR}/flatbuffers/base.h")
        message(FATAL_ERROR "FLATBUFFERS_INCLUDE_DIR must contain flatbuffers/base.h")
    endif()
    foreach(_part MAJOR MINOR REVISION)
        file(STRINGS "${FLATBUFFERS_INCLUDE_DIR}/flatbuffers/base.h" _version_line
            REGEX "^#define[ \t]+FLATBUFFERS_VERSION_${_part}[ \t]+[0-9]+")
        if(NOT _version_line MATCHES "FLATBUFFERS_VERSION_${_part}[ \t]+([0-9]+)")
            message(FATAL_ERROR "Cannot read FlatBuffers ${_part} version from base.h")
        endif()
        set(_fb_${_part} "${CMAKE_MATCH_1}")
    endforeach()
    set(_headers_version "${_fb_MAJOR}.${_fb_MINOR}.${_fb_REVISION}")
    execute_process(COMMAND "${FLATC_EXECUTABLE}" --version
        RESULT_VARIABLE _flatc_result OUTPUT_VARIABLE _flatc_version
        ERROR_VARIABLE _flatc_error OUTPUT_STRIP_TRAILING_WHITESPACE TIMEOUT 5)
    if(NOT _flatc_result STREQUAL "0" OR
       NOT _flatc_version MATCHES "flatc version ([0-9]+\\.[0-9]+\\.[0-9]+)")
        message(FATAL_ERROR "Cannot execute official flatc --version: ${_flatc_error}")
    endif()
    set(_compiler_version "${CMAKE_MATCH_1}")
    if(_fb_MAJOR LESS 2)
        message(FATAL_ERROR "FlatBuffers 2 or newer is required")
    endif()
    if(NOT _compiler_version VERSION_EQUAL _headers_version)
        message(FATAL_ERROR
            "FlatBuffers headers ${_headers_version} do not match flatc ${_compiler_version}")
    endif()
    message(STATUS "FlatBuffers ${_headers_version} (${FLATC_EXECUTABLE})")
endfunction()
