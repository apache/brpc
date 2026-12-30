#!/usr/bin/env bash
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

# Build a single Linux installation prefix, outside bRPC's compiler cache.
set -euo pipefail
export CCACHE_DISABLE=1
profile=$1
prefix=$2
jobs=$(nproc)
manifest="$PWD/.github/scripts/fixed_deps_manifest.py"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

unpack() {
    local name=$1 url sha256 source
    source=$(python3 "$manifest" source "$name")
    read -r url sha256 <<< "$source"
    curl --fail --location --silent --show-error --connect-timeout 15 --max-time 180 \
        --retry 4 --retry-all-errors --retry-delay 3 "$url" -o "$work/$name.tgz"
    echo "$sha256  $work/$name.tgz" | sha256sum --check
    mkdir "$work/$name"
    tar -xzf "$work/$name.tgz" --strip-components=1 -C "$work/$name"
}

install_cmake() {
    local src=$1 build=$2
    shift 2
    cmake -S "$src" -B "$work/$build" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_INSTALL_PREFIX="$prefix" \
        -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_INSTALL_INCLUDEDIR=include "$@"
    cmake --build "$work/$build" --parallel "$jobs"
    cmake --install "$work/$build"
}

install_autotools() (
    cd "$work/$1"
    shift
    ./configure --prefix="$prefix" "$@"
    make -j "$jobs"
    make install
)

install_abseil() {
    unpack abseil
    install_cmake "$work/abseil" abseil-build -DBUILD_TESTING=OFF
}

case "$profile" in
    ut-clang12)
        install_cmake /usr/src/gtest gtest-build -DINSTALL_GTEST=ON
        unpack libunwind
        install_autotools libunwind --disable-tests
        unpack gperftools
        CPPFLAGS="-I$prefix/include" LDFLAGS="-L$prefix/lib" LD_LIBRARY_PATH="$prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
            install_autotools gperftools --enable-frame-pointers
        install_abseil
        ;;
    linux-common)
        unpack thrift
        install_autotools thrift --disable-tests --disable-tutorial --without-rs --without-ruby \
            --without-python --without-java --without-go --without-perl --without-php \
            --without-csharp --without-erlang --without-lua --without-nodejs --without-haskell \
            --without-dotnetcore --without-c_glib --without-qt4 --without-qt5 \
            CXXFLAGS="-Wno-unused-variable"
        test -f "$prefix/lib/libthriftnb.so"
        install_abseil
        ;;
    protobuf)
        unpack "protobuf-$3"
        install_autotools "protobuf-$3" --with-pic CXXFLAGS="-O2 -g0 -std=c++14 -DNDEBUG"
        ;;
    *) echo "Unknown profile: $profile" >&2; exit 1 ;;
esac
