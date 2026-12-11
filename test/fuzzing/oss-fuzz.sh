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

mkdir -p build && cd build

cmake \
    -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
    -DCMAKE_C_FLAGS="$CFLAGS" -DCMAKE_CXX_FLAGS="$CFLAGS" -DCMAKE_CPP_FLAGS="$CFLAGS" \
    -DCMAKE_EXE_LINKER_FLAGS="$CFLAGS" -DLIB_FUZZING_ENGINE="$LIB_FUZZING_ENGINE" \
    -DCMAKE_BUILD_TYPE=Debug -DBUILD_SHARED_LIBS=OFF -DWITH_SNAPPY=ON -DBUILD_UNIT_TESTS=ON -DBUILD_FUZZ_TESTS=ON -DBRPC_FUZZ_USE_LEGACY_RPATH=ON -DWITH_THRIFT=ON -DWITH_ASAN="$WITH_ASAN" ../.

# https://github.com/google/oss-fuzz/pull/10898
make \
    fuzz_butil fuzz_esp fuzz_hpack fuzz_http fuzz_hulu fuzz_json \
    fuzz_redis fuzz_shead fuzz_sofa fuzz_uri \
    fuzz_baidu_rpc fuzz_mongo fuzz_memcache \
    fuzz_couchbase fuzz_streaming fuzz_http_parser \
    fuzz_amf fuzz_rtmp fuzz_thrift --ignore-errors -j$(nproc)

cp test/fuzz_* $OUT/

pushd /lib/x86_64-linux-gnu/
mkdir -p $OUT/lib/
cp libgflags* libprotobuf* libleveldb* libprotoc* libsnappy* libthrift* $OUT/lib/.
popd

for fuzzer in "$OUT"/fuzz_*; do
    [ -f "$fuzzer" ] && [ -x "$fuzzer" ] || continue
    if dependencies=$(LC_ALL=C ldd "$fuzzer" 2>&1); then
        :
    else
        case "$dependencies" in
            *"not a dynamic executable"*|*"statically linked"*)
                # ldd also reports non-ELF files as non-dynamic. Only skip
                # executable ELF files with an entry point, no interpreter,
                # and no dynamic library dependencies.
                if elf_info=$(LC_ALL=C readelf -h -l -d "$fuzzer" 2>&1) &&
                   printf '%s\n' "$elf_info" | grep -Eq 'Type:[[:space:]]+(EXEC|DYN)' &&
                   printf '%s\n' "$elf_info" | grep -Eq 'Entry point address:[[:space:]]+0x0*[1-9a-fA-F][0-9a-fA-F]*([[:space:]]|$)' &&
                   ! printf '%s\n' "$elf_info" | grep -Eq '^[[:space:]]*INTERP[[:space:]]' &&
                   ! printf '%s\n' "$elf_info" | grep -q '(NEEDED)'; then
                    continue
                fi
                ;;
        esac
        echo "Failed to inspect runtime dependencies for $fuzzer:" >&2
        printf '%s\n' "$dependencies" >&2
        exit 1
    fi
    if printf '%s\n' "$dependencies" | grep -q 'not found'; then
        echo "Missing runtime dependency for $fuzzer:" >&2
        printf '%s\n' "$dependencies" >&2
        exit 1
    fi
    printf '%s\n' "$dependencies" |
        awk '$1 ~ /^lib((tcmalloc|profiler)(_[[:alnum:]_]+)?|unwind[^ ]*|lzma)\.so(\.|$)/ && $2 == "=>" && $3 ~ /^\// { print $1, $3 }' |
        while read -r name path; do
            if [ ! "$path" -ef "$OUT/lib/$name" ]; then
                cp -L "$path" "$OUT/lib/$name" || exit 1
            fi
        done || exit 1
done

pushd $SRC/brpc/test/fuzzing
zip $OUT/fuzz_json_seed_corpus.zip  fuzz_json_seed_corpus/*
zip $OUT/fuzz_uri_seed_corpus.zip   fuzz_uri_seed_corpus/*
zip $OUT/fuzz_redis_seed_corpus.zip fuzz_redis_seed_corpus/*
zip $OUT/fuzz_http_seed_corpus.zip  fuzz_http_seed_corpus/*
zip $OUT/fuzz_butil_seed_corpus.zip fuzz_butil_seed_corpus/*
zip $OUT/fuzz_hpack_seed_corpus.zip fuzz_hpack_seed_corpus/*

# Generate rtmp's seeds gen_rtmp_seed_corpus.py
python3 gen_rtmp_seed_corpus.py fuzz_rtmp_seed_corpus
zip $OUT/fuzz_rtmp_seed_corpus.zip  fuzz_rtmp_seed_corpus/*
# Generate thrift's seeds gen_thrift_seed_corpus.py
python3 gen_thrift_seed_corpus.py fuzz_thrift_seed_corpus
zip $OUT/fuzz_thrift_seed_corpus.zip fuzz_thrift_seed_corpus/*
popd
