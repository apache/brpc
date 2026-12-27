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

# Fully static executables have no ELF RPATH for CMake to rewrite on install.
skip_build_rpath=OFF
case " $CFLAGS $LIB_FUZZING_ENGINE " in
    *" -static "*|*" -static-pie "*) skip_build_rpath=ON ;;
esac

mkdir -p build && cd build

# Use transitive RPATH so indirect dependencies load from the bundled lib/ too.
cmake \
    -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
    -DCMAKE_C_FLAGS="$CFLAGS" -DCMAKE_CXX_FLAGS="$CFLAGS" -DCMAKE_CPP_FLAGS="$CFLAGS" \
    -DCMAKE_EXE_LINKER_FLAGS="$CFLAGS -Wl,--disable-new-dtags" -DLIB_FUZZING_ENGINE="$LIB_FUZZING_ENGINE" \
    -DCMAKE_SKIP_BUILD_RPATH="$skip_build_rpath" -DCMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG="$PWD/test" \
    -DWITH_ASAN="$WITH_ASAN" \
    -DCMAKE_BUILD_TYPE=Debug -DBUILD_SHARED_LIBS=OFF -DWITH_SNAPPY=ON -DBUILD_UNIT_TESTS=ON -DBUILD_FUZZ_TESTS=ON -DWITH_THRIFT=ON ../.

cmake --build . --config Debug --target brpc_fuzzers -j"$(nproc)"

# Installation removes build paths. Discover the selected libraries on the
# build copies, before any old contents of OUT can affect the loader.
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
env -u DESTDIR cmake --install . --config Debug --component brpc_fuzzers --prefix "$stage"
mkdir "$stage/lib"

dependencies() {
    if ! deps=$(LC_ALL=C env -u LD_LIBRARY_PATH -u LD_PRELOAD ldd "$1" 2>&1); then
        # Fully static executables have no shared dependencies.
        if info=$(LC_ALL=C readelf -d "$1" 2>&1) &&
           ! printf '%s\n' "$info" | grep -q '(NEEDED)'; then
            return 0
        fi
        echo "$1: $deps" >&2
        exit 1
    fi
    if printf '%s\n' "$deps" | grep -q 'not found'; then
        echo "$1: $deps" >&2
        exit 1
    fi
    # A slash in DT_NEEDED bypasses RPATH, even for a relative path.
    # The ELF interpreter itself is expected to be absolute.
    headers=$(LC_ALL=C readelf -lW "$1")
    interpreter=$(printf '%s\n' "$headers" | sed -n 's/.*Requesting program interpreter: \(.*\)\]/\1/p')
    printf '%s\n' "$deps" | awk -v interpreter="$interpreter" -v binary="$1" '
        index($1, "/") && $1 != interpreter {
            print binary ": non-relocatable dependency: " $0 > "/dev/stderr"
            exit 1
        }
        $2 == "=>" {
            name = $1
            sub(/^.*=> /, "")
            sub(/ \(0x[[:xdigit:]]+\)$/, "")
            print name, $0
        }'
}

# Keep bundling brpc dependencies from system installations. Also include
# private libraries pulled in transitively, regardless of their SONAME.
system_library() {
    case "$1" in
        libgflags*|libprotobuf*|libleveldb*|libprotoc*|libsnappy*|libthrift*|\
        libtcmalloc*|libprofiler*|libunwind*|liblzma*) return 1 ;;
    esac
    # Only direct children of loader directories are system libraries.
    # Shell globs also match slashes, so exclude deeper paths first.
    case "${2%/*}" in
        /lib/*/*|/usr/lib/*/*) return 1 ;;
        /lib|/lib32|/lib64|/libx32|/usr/lib|/usr/lib32|/usr/lib64|/usr/libx32|\
        /lib/*-linux-gnu*|/usr/lib/*-linux-gnu*) return 0 ;;
        *) return 1 ;;
    esac
}

for binary in "$stage"/fuzz_*; do
    dependencies "test/${binary##*/}" > "$stage/deps"
    while read -r name path; do
        system_library "$name" "$path" && continue
        if [ -f "$stage/lib/$name" ]; then
            cmp -s "$path" "$stage/lib/$name" || {
                echo "Conflicting libraries for $name: $path" >&2
                exit 1
            }
        else
            cp -L "$path" "$stage/lib/$name"
        fi
    done < "$stage/deps"
done

verify_package() {
    for binary in "$stage"/fuzz_*; do
        dependencies "$1/${binary##*/}" > "$stage/deps"
        while read -r name path; do
            if [ ! -f "$stage/lib/$name" ] && system_library "$name" "$path"; then
                continue
            fi
            if [ ! -f "$stage/lib/$name" ] || [ ! "$path" -ef "$1/lib/$name" ]; then
                echo "${binary##*/} loaded $name outside the package: $path" >&2
                exit 1
            fi
        done < "$stage/deps"
    done
}

# Check for build-only RUNPATHs before publishing, then check for stale files in OUT.
verify_package "$stage"
mkdir -p "${OUT:?}/lib"
cp -R --remove-destination "$stage"/fuzz_* "$stage/lib" "$OUT/"
verify_package "$OUT"

cd "$SRC/brpc/test/fuzzing"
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
