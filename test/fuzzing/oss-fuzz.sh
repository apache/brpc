#!/usr/bin/env sh
#
# Licensed to the Apache Software Foundation (ASF) under one or more
# contributor license agreements.  See the NOTICE file distributed with
# this work for additional information regarding copyright ownership.
# The ASF licenses this file to You under the Apache License, Version 2.0
# (the "License"); you may not use this file except in compliance with
# the License.  You may obtain a copy of the License at
#
#    http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

set -e

if [ "$SANITIZER" = "undefined" ]
then
    sed -i '/static void DoProfiling/i __attribute__((no_sanitize("undefined")))'   src/brpc/builtin/hotspots_service.cpp
    sed -i '/void PProfService::heap/i __attribute__((no_sanitize("undefined")))'   src/brpc/builtin/pprof_service.cpp
    sed -i '/void PProfService::growth/i __attribute__((no_sanitize("undefined")))' src/brpc/builtin/pprof_service.cpp
fi

WITH_ASAN=OFF
if [ "$SANITIZER" = "address" ]; then
    WITH_ASAN=ON
fi

mkdir -p build
cd build

cmake \
    -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
    -DCMAKE_C_FLAGS="$CFLAGS" -DCMAKE_CXX_FLAGS="$CFLAGS" -DCMAKE_CPP_FLAGS="$CFLAGS" \
    -DCMAKE_EXE_LINKER_FLAGS="$CFLAGS" -DLIB_FUZZING_ENGINE="$LIB_FUZZING_ENGINE" \
    -DCMAKE_BUILD_TYPE=Debug -DBUILD_SHARED_LIBS=OFF -DWITH_SNAPPY=ON -DBUILD_UNIT_TESTS=ON -DBUILD_FUZZ_TESTS=ON \
    -DBRPC_FUZZ_USE_LEGACY_RPATH=ON -DWITH_THRIFT=ON -DWITH_ASAN="$WITH_ASAN" ../.

# https://github.com/google/oss-fuzz/pull/10898
cmake --build . --target brpc_fuzzers -j"$(nproc)"

sh "$SRC/brpc/test/fuzzing/package_fuzzers.sh" .

cd "$SRC/brpc/test/fuzzing"
# zip updates existing archives in place, retaining removed seeds. Start
# with fresh archives and generated inputs even when reusing the workspace.
stage=$(mktemp -d "$OUT/.seeds.XXXXXX")
trap 'rm -rf "$stage"' EXIT
for target in json uri redis http butil hpack; do
    corpus="fuzz_${target}_seed_corpus"
    zip "$stage/$corpus.zip" "$corpus"/*
done
for target in rtmp thrift; do
    corpus="fuzz_${target}_seed_corpus"
    python3 "gen_${target}_seed_corpus.py" "$stage/$corpus"
    (cd "$stage" && zip "$corpus.zip" "$corpus"/*)
done
mv "$stage"/*.zip "$OUT/"
