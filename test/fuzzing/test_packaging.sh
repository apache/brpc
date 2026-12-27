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

# Exercise the actual OSS-Fuzz script with a small Linux project. Requires
# clang, CMake, binutils, Python 3 and zip. No brpc build is needed.
set -eu
fuzzing=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
unset LD_LIBRARY_PATH LD_PRELOAD
export SRC="$work" OUT="$work/out" DESTDIR="$work/outer"
export CC=clang CXX=clang++ SANITIZER=coverage CFLAGS="" LIB_FUZZING_ENGINE=""
mkdir -p "$SRC/brpc/test" "$OUT/lib" "$work/prefix"
cp -R "$fuzzing" "$SRC/brpc/test/"
cd "$SRC/brpc"

cat > CMakeLists.txt <<'CMAKE'
cmake_minimum_required(VERSION 3.16)
project(probe C)
add_executable(fuzz_probe main.c)
target_link_libraries(fuzz_probe PRIVATE "${CMAKE_SOURCE_DIR}/../prefix/libtcmalloc_probe.so")
# Exercise a nested /usr/lib path without writing to system directories.
# The loader preserves the spelling of the search path in ldd output.
set_target_properties(fuzz_probe PROPERTIES
    BUILD_RPATH "/usr/lib/../..${CMAKE_SOURCE_DIR}/../prefix"
    INSTALL_RPATH "$ORIGIN/lib")
add_custom_target(brpc_fuzzers DEPENDS fuzz_probe)
install(TARGETS fuzz_probe RUNTIME DESTINATION . COMPONENT brpc_fuzzers)
CMAKE
echo 'int probe(void); int main(void) { return probe() != 42; }' > main.c
echo 'int value(void); int probe(void) { return value(); }' > probe.c
echo 'int value(void) { return 42; }' > value.c

# Without a SONAME the linker records the absolute path in the parent DSO.
dep="$work/prefix/libunwind_probe.so"
build_libs() {
    clang -shared -fPIC value.c "$@" -o "$dep"
    clang -shared -fPIC probe.c "$dep" -Wl,-soname,libtcmalloc_probe.so \
        -o "$work/prefix/libtcmalloc_probe.so"
}
expect_rejection() {
    if sh "$fuzzing/oss-fuzz.sh" > "$work/log" 2>&1; then
        echo "Accepted non-relocatable dependency: $1" >&2
        exit 1
    fi
    grep -F "non-relocatable dependency" "$work/log" | grep -F "$1" || {
        cat "$work/log" >&2
        exit 1
    }
}
build_libs
expect_rejection "$dep"
# This path resolves only when the working directory is brpc/build.
relative=../../prefix/libunwind_probe.so
build_libs -Wl,-soname,"$relative"
expect_rejection "$relative"

# The third library has no brpc-specific name and no system installation.
private="$work/prefix/libz_probe.so"
echo 'int answer(void) { return 42; }' > answer.c
clang -shared -fPIC answer.c -Wl,-soname,libz_probe.so -o "$private"
echo 'int answer(void); int value(void) { return answer(); }' > value.c
# A private RUNPATH can still select the build copy even after bundling.
build_libs -Wl,-soname,libunwind_probe.so -Wl,--enable-new-dtags,-rpath,"$work/prefix" "$private"
if sh "$fuzzing/oss-fuzz.sh" > "$work/log" 2>&1; then
    echo "Accepted a dependency loaded outside the package" >&2
    exit 1
fi
grep -F "loaded libz_probe.so outside the package" "$work/log"
test ! -e "$OUT/fuzz_probe"

build_libs -Wl,-soname,libunwind_probe.so "$private"
echo stale > "$OUT/lib/libunwind_probe.so"
sh "$fuzzing/oss-fuzz.sh"
test ! -e "$DESTDIR"
ldd build/test/fuzz_probe | grep -F 'libz_probe.so => /usr/lib/'
cmp "$dep" "$OUT/lib/libunwind_probe.so"
cmp "$private" "$OUT/lib/libz_probe.so"
test ! -e "$OUT/lib/libc.so.6"
mv "$work/prefix" "$work/hidden"
mv "$OUT" "$work/relocated"
cd "$work"
"$work/relocated/fuzz_probe"
