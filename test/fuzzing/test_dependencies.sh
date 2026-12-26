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

# Linux integration test for Debian with clang, libgtest-dev, libgmock-dev,
# libgoogle-perftools-dev and libunwind-dev (built with LZMA support).
set -eu
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
lib=/usr/lib/$(gcc -print-multiarch)
export OUT="$work/out"
unset LD_LIBRARY_PATH LD_PRELOAD

build_rtmp() {
    cmake -S . -B "$work/build" -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
        -DBUILD_UNIT_TESTS=ON -DBUILD_FUZZ_TESTS=ON -DLIB_FUZZING_ENGINE=-fsanitize=fuzzer \
        -DDOWNLOAD_GTEST=OFF -DBRPC_SYSTEM_GTEST_SOURCE_DIR=/usr/src/googletest "$@"
    cmake --build "$work/build" --target fuzz_rtmp -j "${JOBS:-4}"
}

binary="$work/build/test/fuzz_rtmp"
# Debian's x86_64 libunwind.a contains non-PIC relocations. Limit the
# non-PIE link to the static archive checks below.
archive_link_flags=
if [ "$(gcc -print-multiarch)" = x86_64-linux-gnu ]; then
    archive_link_flags=-no-pie
fi
build_rtmp -DGPERFTOOLS_TCMALLOC_AND_PROFILER="$lib/libtcmalloc_and_profiler.a" \
    -DCMAKE_EXE_LINKER_FLAGS="$archive_link_flags" \
    -DGPERFTOOLS_UNWIND_LIBRARY="$lib/libunwind.a"
readelf -d "$binary" | grep 'NEEDED.*liblzma\.so'

# Metadata for another installation must not hide the archive's LZMA dependency.
mkdir "$work/other"
cat > "$work/other/libunwind.pc" <<EOF
libdir=$work/other
Name: libunwind
Description: libunwind without compression support
Version: 1.6
Libs: -lunwind
EOF
PKG_CONFIG_PATH="$work/other" build_rtmp
readelf -d "$binary" | grep 'NEEDED.*liblzma\.so'

# Reconfigure without clearing the cache. A build ID makes the matching
# archive's private linker flags observable even if the fallback also links.
mkdir "$work/matching"
sed "s|^libdir=.*|libdir=$lib|" "$work/other/libunwind.pc" > "$work/matching/libunwind.pc"
echo 'Libs.private: -llzma -lz -Wl,--build-id=0x0123456789abcdef' >> "$work/matching/libunwind.pc"
PKG_CONFIG_PATH="$work/matching" build_rtmp
readelf -n "$binary" | grep -F 'Build ID: 0123456789abcdef'

# Find libunwind beside the selected archive even with a system copy installed.
mkdir -p "$work/static/lib"
cp "$lib/libtcmalloc_and_profiler.a" "$work/static/lib/"
cp -a "$lib"/libunwind.so* "$work/static/lib/"
build_rtmp -UGPERFTOOLS_TCMALLOC_AND_PROFILER -UGPERFTOOLS_UNWIND_LIBRARY \
    -DGperftools_ROOT_DIR="$work/static"
grep -Fx "GPERFTOOLS_UNWIND_LIBRARY:FILEPATH=$work/static/lib/libunwind.so" \
    "$work/build/CMakeCache.txt"
ldd "$binary" | grep -F "$work/static/lib/libunwind.so"

# Require the loader to select the custom installation over the system copy.
mkdir -p "$work/prefix/lib"
cp -a "$lib"/libtcmalloc_and_profiler.so* "$work/prefix/lib/"
# Distinguish the selected library from the system copy with the same SONAME.
printf 'custom build' >> "$work/prefix/lib/libtcmalloc_and_profiler.so"
build_rtmp -UCMAKE_EXE_LINKER_FLAGS -UGPERFTOOLS_TCMALLOC_AND_PROFILER \
    -DGperftools_ROOT_DIR="$work/prefix"
ldd "$binary" | grep -F "$work/prefix/lib/libtcmalloc_and_profiler.so"

# Keep both build paths even when the project defaults to the install RPATH.
build_rtmp -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON
ldd "$binary" | grep -F "$work/prefix/lib/libtcmalloc_and_profiler.so"

# A directly copied fuzzer must also find libraries beside the executable.
mkdir -p "$work/direct/lib"
cp "$binary" "$work/direct/"
cp -a "$lib"/libprotobuf.so* "$work/direct/lib/"
ldd "$work/direct/fuzz_rtmp" | grep -F "$work/direct/lib/libprotobuf.so"

# The installed RPATH must exclude the custom prefix even if CMake would append it.
build_rtmp -DBRPC_FUZZ_USE_LEGACY_RPATH=ON -DCMAKE_INSTALL_RPATH_USE_LINK_PATH=ON
cmake --build "$work/build" --target brpc_fuzzers -j "${JOBS:-4}"
sh test/fuzzing/package_fuzzers.sh "$work/build"
readelf -d "$OUT/fuzz_rtmp" | grep '(RPATH)' | grep -F '[$ORIGIN/lib]'
ldd "$OUT/fuzz_rtmp" | grep -F "$OUT/lib/libprotobuf.so"

# A stale but still loadable copy must be refreshed on the next packaging run.
name=$(ldd "$binary" | awk '/libtcmalloc_and_profiler\.so/ {print $1}')
protobuf=$(ldd "$binary" | awk '$1 ~ /^libprotobuf\.so/ {print $3}')
printf 'stale' >> "$OUT/lib/$name"
printf 'stale' >> "$OUT/lib/${protobuf##*/}"
LD_LIBRARY_PATH="$OUT/lib" sh test/fuzzing/package_fuzzers.sh "$work/build"
cmp "$work/prefix/lib/$name" "$OUT/lib/$name"
cmp "$protobuf" "$OUT/lib/${protobuf##*/}"

# An absolute preload can make ldd omit the SONAME and => for a required library.
printf 'stale' >> "$OUT/lib/${protobuf##*/}"
LD_PRELOAD="$protobuf" sh test/fuzzing/package_fuzzers.sh "$work/build"
cmp "$protobuf" "$OUT/lib/${protobuf##*/}"

# Ignore stale binaries in the default location after changing output paths.
cmake -S . -B "$work/build" -DCMAKE_RUNTIME_OUTPUT_DIRECTORY="$work/build/custom bin"
cmake --build "$work/build" --target brpc_fuzzers -j "${JOBS:-4}"
printf 'stale' > "$binary"
sh test/fuzzing/package_fuzzers.sh "$work/build"
cmp "$work/prefix/lib/$name" "$OUT/lib/$name"
test ! -e "$OUT/brpc-fuzzers.txt"

# A failed install RPATH check must leave the last working binary intact.
cp "$OUT/fuzz_rtmp" "$work/original"
cmake -S . -B "$work/build" -DCMAKE_SKIP_INSTALL_RPATH=ON
cmake --build "$work/build" --target brpc_fuzzers -j "${JOBS:-4}"
if sh test/fuzzing/package_fuzzers.sh "$work/build" 2>"$work/error"; then
    echo "Accepted a package without the install RPATH" >&2
    exit 1
fi
grep -F "outside the package" "$work/error"
cmp "$work/original" "$OUT/fuzz_rtmp"

# Two executables can require different builds of the same SONAME. Reject
# the pair before either executable or library reaches the existing package.
echo 'int main(void) { return 0; }' > "$work/main.c"
cat > "$work/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.16)
project(packaging C)
include("${FUZZING_DIR}/FuzzPackaging.cmake")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test")
if(SINGLE_PROBE)
    add_executable(fuzz_probe main.c)
    if(CMAKE_CONFIGURATION_TYPES)
        set_target_properties(fuzz_probe PROPERTIES OUTPUT_NAME "probe-$<CONFIG>")
    endif()
    brpc_install_fuzzers(fuzz_probe)
    return()
endif()
foreach(target fuzz_custom fuzz_system)
    add_executable(${target} main.c)
    target_link_options(${target} PRIVATE -Wl,--no-as-needed)
endforeach()
target_link_libraries(fuzz_custom PRIVATE "${CMAKE_SOURCE_DIR}/prefix/lib/libtcmalloc_and_profiler.so")
target_link_libraries(fuzz_system PRIVATE tcmalloc_and_profiler)
brpc_install_fuzzers(fuzz_custom fuzz_system)
EOF
# Global RPATH defaults must not hide the custom library during discovery.
cmake -S "$work" -B "$work/conflict" -DFUZZING_DIR="$PWD/test/fuzzing" \
    -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON -DCMAKE_SKIP_BUILD_RPATH=ON
cmake --build "$work/conflict"
if sh test/fuzzing/package_fuzzers.sh "$work/conflict" 2>"$work/error"; then
    echo "Accepted conflicting copies of $name" >&2
    exit 1
fi
grep -F "Conflicting copies of $name" "$work/error"
test ! -e "$OUT/fuzz_custom"
cmp "$work/prefix/lib/$name" "$OUT/lib/$name"

# A fully static ELF has no RPATH to rewrite during installation.
cmake -S "$work" -B "$work/probe" -DFUZZING_DIR="$PWD/test/fuzzing" \
    -DSINGLE_PROBE=ON -DCMAKE_EXE_LINKER_FLAGS=-static
cmake --build "$work/probe" --target brpc_fuzzers
sh test/fuzzing/package_fuzzers.sh "$work/probe"
"$OUT/fuzz_probe"

# A scoped switch to static linking still needs the packaged runtime path.
cmake -S "$work" -B "$work/probe" \
    -DCMAKE_EXE_LINKER_FLAGS=-Wl,--push-state,-static,-lm,--pop-state
cmake --build "$work/probe" --target brpc_fuzzers
sh test/fuzzing/package_fuzzers.sh "$work/probe"
readelf -d "$OUT/fuzz_probe" | grep 'RPATH' | grep -F "\$ORIGIN/lib"

# Install the requested configuration, including its output name and link mode.
if command -v ninja >/dev/null && cmake --help | grep -q 'Ninja Multi-Config'; then
    cmake -S "$work" -B "$work/multi" -G "Ninja Multi-Config" \
        -DFUZZING_DIR="$PWD/test/fuzzing" -DSINGLE_PROBE=ON \
        -DCMAKE_EXE_LINKER_FLAGS_DEBUG=-static
    for config in Debug Release; do
        cmake --build "$work/multi" --config "$config" --target brpc_fuzzers
        sh test/fuzzing/package_fuzzers.sh "$work/multi" --config "$config"
        "$OUT/probe-$config"
    done
    readelf -d "$OUT/probe-Release" | grep 'RPATH' | grep -F '$ORIGIN/lib'
fi
