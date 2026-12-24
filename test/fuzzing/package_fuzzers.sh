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

# Stage only this build's fuzzers. CMake replaces the build RPATH with
# $ORIGIN/lib on installation, so discover dependencies on the build copies.
set -eu
build=$1
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
stage="$work/stage"
manifest="$work/brpc-fuzzers.txt"
shift
cmake --install "$build" --component brpc_fuzzers --prefix "$stage" "$@"
mv "$stage/brpc-fuzzers.txt" "$manifest"
mkdir "$stage/lib"

inspect_fuzzer() {
    fuzzer=$1
    mode=$2
    # A reused output directory may already be on LD_LIBRARY_PATH. Check
    # what the binary's own search paths and the system loader resolve.
    if dependencies=$(LC_ALL=C env -u LD_LIBRARY_PATH ldd "$fuzzer" 2>&1); then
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
                    return 0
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
    libraries=$(printf '%s\n' "$dependencies" |
        awk '
            $2 != "=>" || $3 !~ /^\// { next }
            $1 ~ /^lib(gflags|protobuf|leveldb|protoc|snappy|thrift).*\.so(\.|$)/ ||
            $1 ~ /^lib((tcmalloc|profiler)(_[[:alnum:]_]+)?|unwind[^ ]*|lzma)\.so(\.|$)/ {
                name = $1
                sub(/^.*=> /, "")
                sub(/ \(0x[[:xdigit:]]+\)$/, "")
                print name, $0
            }') || exit 1
    printf '%s\n' "$libraries" |
        while read -r name path; do
            [ -n "$name" ] || continue
            if [ "$mode" = copy ]; then
                # All fuzzers share one library directory. A later copy with
                # the same SONAME must not change what an earlier target loads.
                if [ ! -f "$stage/lib/$name" ]; then
                    cp -L "$path" "$stage/lib/$name" || exit 1
                elif ! cmp -s "$path" "$stage/lib/$name"; then
                    echo "Conflicting copies of $name while packaging $fuzzer: $path" >&2
                    exit 1
                fi
            elif [ "$(realpath "$path")" != "$libdir/$name" ]; then
                echo "$fuzzer resolved $name outside the package: $path" >&2
                exit 1
            fi
        done || exit 1
}

while IFS= read -r binary; do
    inspect_fuzzer "$binary" copy
done < "$manifest"

verify_package() {
    libdir=$(realpath "$1/lib")
    while IFS= read -r binary; do
        inspect_fuzzer "$1/${binary##*/}" verify
    done < "$manifest"
}

# Check the install RPATH before replacing a working package, then check
# again at the final location where other libraries may already exist.
verify_package "$stage"
mkdir -p "${OUT:?}/lib"
cp -R --remove-destination "$stage/." "$OUT/"
verify_package "$OUT"
