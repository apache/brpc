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

# Debian Linux with clang, libgtest-dev, libgmock-dev, libgoogle-perftools-dev,
# libunwind-dev, liblzma-dev and zlib1g-dev.
set -eu
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
unset LD_LIBRARY_PATH LD_PRELOAD
lib=/usr/lib/$(gcc -print-multiarch)

configure() {
    cmake -S . -B "$work/build" -G "Unix Makefiles" \
        -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
        -DBUILD_UNIT_TESTS=ON -DBUILD_FUZZ_TESTS=ON -DLIB_FUZZING_ENGINE=-fsanitize=fuzzer \
        -DDOWNLOAD_GTEST=OFF -DBRPC_SYSTEM_GTEST_SOURCE_DIR=/usr/src/googletest "$@"
}

build() {
    configure "$@"
    cmake --build "$work/build" --target fuzz_rtmp fuzz_http_parser -j "${JOBS:-4}"
}

# vptr instrumentation introduces a strong reference to MallocExtension RTTI.
build -DCMAKE_CXX_FLAGS=-fsanitize=vptr -DCMAKE_SKIP_BUILD_RPATH=ON
binary="$work/build/test/fuzz_rtmp"
readelf -d "$binary" | grep 'NEEDED.*libtcmalloc_and_profiler'
mkdir -p "$work/direct/lib"
cp "$binary" "$work/direct/"
cp -a "$lib"/libprotobuf.so* "$work/direct/lib/"
ldd "$work/direct/fuzz_rtmp" | grep -F "$work/direct/lib/libprotobuf.so"
"$work/direct/fuzz_rtmp" -runs=0
"$work/build/test/fuzz_http_parser" -runs=0

# A build-tree executable must still prefer the selected shared installation.
mkdir -p "$work/shared/lib"
cp -a "$lib"/libtcmalloc_and_profiler.so* "$work/shared/lib/"
build -DCMAKE_SKIP_BUILD_RPATH=OFF -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON \
    -UGPERFTOOLS_TCMALLOC_AND_PROFILER -DGperftools_ROOT_DIR="$work/shared" \
    -DCMAKE_INSTALL_RPATH_USE_LINK_PATH=ON
ldd "$binary" | grep -F "$work/shared/lib/libtcmalloc_and_profiler.so"
cp "$binary" "$work/direct/"
ldd "$work/direct/fuzz_rtmp" | grep -F "$work/direct/lib/libprotobuf.so"

# The installed executable must not retain the selected build-time prefix.
cmake --build "$work/build" --target brpc_fuzzers -j "${JOBS:-4}"
env -u DESTDIR cmake --install "$work/build" --component brpc_fuzzers --prefix "$work/installed"
readelf -d "$work/installed/fuzz_rtmp" | grep 'PATH)' | grep -F '[$ORIGIN/lib]'

# A private static installation without pkg-config metadata. System copies
# can mask a wrong selection, so check the actual link command as well.
mkdir -p "$work/prefix/lib"
for name in tcmalloc_and_profiler unwind lzma z; do
    cp "$lib/lib$name.a" "$work/prefix/lib/"
done
flags=
if [ "$(gcc -print-multiarch)" = x86_64-linux-gnu ]; then
    flags=-no-pie # Debian's x86_64 libunwind.a contains non-PIC relocations.
fi
build -UGPERFTOOLS_TCMALLOC_AND_PROFILER -DGperftools_ROOT_DIR="$work/prefix" \
    -DCMAKE_EXE_LINKER_FLAGS="$flags"
for archive in "$work/prefix/lib/"*.a; do
    grep -Fq "$archive" "$work/build/test/CMakeFiles/fuzz_rtmp.dir/link.txt"
done

# The linker can select the same archive through -l and an explicit -L.
build -DGPERFTOOLS_TCMALLOC_AND_PROFILER:STRING=tcmalloc_and_profiler \
    -DCMAKE_EXE_LINKER_FLAGS="$flags -L$work/prefix/lib"
grep -Fq "$work/prefix/lib/libunwind.a" "$work/build/test/CMakeFiles/fuzz_rtmp.dir/link.txt"

# Check each flag source independently, with gperftools still in the cache.
check_no_tcmalloc() {
    if grep -Eq 'tcmalloc|libprofiler' "$work/build/test/CMakeFiles/fuzz_rtmp.dir/link.txt"; then
        echo "ASan fuzzer linked gperftools" >&2
        exit 1
    fi
}
configure -DWITH_ASAN=OFF -DCMAKE_EXE_LINKER_FLAGS= -DCMAKE_CXX_FLAGS=-fsanitize=address
check_no_tcmalloc
configure -DCMAKE_CXX_FLAGS= -DLIB_FUZZING_ENGINE=-fsanitize=fuzzer,address
check_no_tcmalloc

# Reuse the same build tree to exercise the allocator switch.
build -DCMAKE_CXX_FLAGS= -DCMAKE_EXE_LINKER_FLAGS= -DWITH_ASAN=ON
check_no_tcmalloc
if ldd "$binary" | grep -E 'tcmalloc|libprofiler'; then
    echo "ASan fuzzer linked gperftools" >&2
    exit 1
fi
"$binary" -runs=0
