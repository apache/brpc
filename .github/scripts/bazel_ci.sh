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

set -euo pipefail

# Retry only dependency resolution. A compile or test failure is final.
retry_fetch() {
    local delay
    for delay in 5 15 30; do
        bazel "$@" && return 0
        # Drop any poisoned Skyframe registry entry before retrying.
        if [[ ${1:-} != --batch && ${1:-} != --version ]]; then
            bazel shutdown || true
        fi
        echo "Retrying Bazel dependency fetch in ${delay}s" >&2
        sleep "$delay"
    done
    bazel "$@"
}

# flatbuffers-on.py tests a separate checkout made with git ls-files, which
# omits the ignored lockfile. Intercept its one batch test in that checkout,
# preserving the output root, test arguments and evidence collection.
if [[ ${0##*/} == bazel ]]; then
    export PATH="${PATH#*:}"
    if [[ $1 == --version ]]; then
        exec bazel "$@"
    fi
    if [[ -f "$GITHUB_WORKSPACE/MODULE.bazel.lock" ]]; then
        cp "$GITHUB_WORKSPACE/MODULE.bazel.lock" .
    fi
    # --batch --output_user_root=... test <options and targets>
    retry_fetch "$1" "$2" fetch "${@:4}"
    if [[ -n ${BRPC_BAZEL_DISK_CACHE:-} ]]; then
        set -- "$@" --disk_cache="$BRPC_BAZEL_DISK_CACHE" --build_event_json_file="$RUNNER_TEMP/flatbuffers.bep"
    fi
    exec bazel "$@"
fi

stage=${1:-run}
if [[ $stage == --version ]]; then
    retry_fetch --version
    exit
fi

profile=$BRPC_BAZEL_PROFILE
all_flags=(
    --define with_mesalink=false
    --define with_glog=true
    --define with_thrift=true
    --define BRPC_WITH_RDMA=true
    --define BRPC_WITH_FLATBUFFERS=true
    --define BRPC_WITH_UBRING=true
    --define BRPC_WITH_BORINGSSL=true
    --define BRPC_WITH_GOOGLE_CRC32C=true
    --define with_debug_bthread_sche_safety=true
    --define with_debug_lock=true
    --define with_asan=true
    --define with_bthread_tracer=true
    --define BRPC_WITH_NO_PTHREAD_MUTEX_HOOK=true
    --define with_babylon_counter=true
)
all_targets=(//:brpc //example/... //test:brpc_flatbuffers_rdma_unittest)

# fetch inherits test --config=test, undefined in the example's rc.
fetch_example() (
    cd example/build_with_bazel_module && retry_fetch build --nobuild "$@" -- //...
)

external_space() {
    local output="$RUNNER_TEMP/external-space"
    : > "$output"
    GITHUB_OUTPUT="$output" python3 .github/scripts/bazel_snapshot.py space external &&
        grep -qx available=true "$output"
}

build_example() {
    local bep="" status=0
    local -a cache_flags=()
    if [[ -d ${BRPC_BAZEL_DISK_CACHE:-} ]]; then
        trap 'rm -rf "$BRPC_BAZEL_DISK_CACHE"' EXIT
    fi
    bazel clean --expunge
    if [[ -d ${BRPC_BAZEL_DISK_CACHE:-} ]]; then
        if external_space; then
            bep="$RUNNER_TEMP/external.bep"
            cache_flags=(--disk_cache="$BRPC_BAZEL_DISK_CACHE" --build_event_json_file="$bep")
        else
            rm -rf "$BRPC_BAZEL_DISK_CACHE"
        fi
    fi
    fetch_example "${flags[@]}"
    (cd example/build_with_bazel_module &&
        bazel build "${flags[@]}" "${cache_flags[@]}" -- //...) || status=$?
    # A failed build can still report cache hits. Preserve Bazel's exit code.
    if [[ -f $bep ]]; then
        python3 .github/scripts/bazel_snapshot.py bep "$bep" || echo "::warning::Could not summarize $bep"
    fi
    return "$status"
}

prebuild=(//:brpc @com_google_googletest//:gtest)
case "$profile" in
    gcc-ut|clang-ut|new-pb)
        flags=(--config=rdma --config=ubring)
        if [[ $profile == gcc-ut ]]; then
            flags+=(--define=BRPC_WITH_GOOGLE_CRC32C=true)
        elif [[ $profile == new-pb ]]; then
            flags+=(--define with_bthread_tracer=true --define with_babylon_counter=true)
        fi
        targets=(//test/...)
        ;;
    gcc-all|clang-all)
        flags=("${all_flags[@]}")
        if [[ $stage == external ]]; then
            build_example
            exit
        fi
        if [[ $stage == run && -n ${BRPC_BAZEL_DISK_CACHE:-} ]]; then
            # Only a successful root build hands the working cache to external.
            trap 'if (( $? != 0 )); then rm -rf "$BRPC_BAZEL_DISK_CACHE"; fi' EXIT
        fi
        targets=("${all_targets[@]}")
        ;;
    rdma)
        flags=(--config=rdma --define=BRPC_WITH_FLATBUFFERS=true)
        targets=(
            //test:brpc_rdma_unittest
            //test:brpc_rdma_handshake_unittest
            //test:brpc_rdma_handshake_v3_unittest
            //test:brpc_rdma_handshake_retry_unittest
            //test:brpc_rdma_rpc_unittest
            //test:brpc_srq_unittest
            //test:brpc_flatbuffers_rdma_unittest
        )
        ;;
    macos)
        flags=(--verbose_failures)
        targets=(//:brpc -//example/...)
        prebuild=("${targets[@]}")
        ;;
    flatbuffers)
        if [[ $stage == run ]]; then
            retry_fetch --version
            mkdir -p "$RUNNER_TEMP/fb-bin"
            ln -sf "$GITHUB_WORKSPACE/.github/scripts/bazel_ci.sh" "$RUNNER_TEMP/fb-bin/bazel"
            PATH="$RUNNER_TEMP/fb-bin:$PATH" python3 .github/scripts/flatbuffers-on.py \
                --build-system bazel --work "$FB_WORK" --jobs 2
            if [[ -n ${BRPC_BAZEL_DISK_CACHE:-} ]]; then
                python3 .github/scripts/bazel_snapshot.py bep "$RUNNER_TEMP/flatbuffers.bep"
            fi
            exit
        fi
        flags=(--define=BRPC_WITH_FLATBUFFERS=true)
        ;;
esac

if [[ $stage == downloads ]]; then
    retry_fetch fetch --repo=@openssl
    if [[ $profile == macos ]]; then
        retry_fetch fetch "${flags[@]}" //:brpc
    else
        retry_fetch fetch "${flags[@]}" //:brpc //test/...
    fi
    # The Linux Bazel 7 snapshot also serves both all-options builds.
    # Thrift's BUILD overlay collides with build/ on case-insensitive macOS volumes.
    if [[ $profile != macos && $profile != new-pb ]]; then
        retry_fetch fetch --repo=@boringssl --repo=@com_github_google_flatbuffers \
            --repo=@org_apache_thrift
        retry_fetch build --nobuild "${all_flags[@]}" -- "${all_targets[@]}"
        fetch_example "${all_flags[@]}"
    fi
    exit
fi

# .bazelrc implicitly selects this config on test (and fetch), but the
# prebuild and both warmup stages use build. Apply it before user overrides.
build_flags=("${flags[@]}")
case "$profile" in
    gcc-ut|clang-ut|new-pb|rdma|flatbuffers) build_flags=(--config=test "${flags[@]}") ;;
esac

if [[ $stage == vendor ]]; then
    prebuild=(@com_google_protobuf//:protobuf @com_github_google_leveldb//:leveldb @openssl//:ssl)
    if [[ $profile != macos ]]; then
        prebuild+=(@com_google_googletest//:gtest)
    fi
fi
if [[ $stage != run ]]; then
    targets=("${prebuild[@]}")
fi

retry_fetch fetch "${flags[@]}" -- "${targets[@]}"
if [[ -n ${BRPC_BAZEL_DISK_CACHE:-} ]]; then
    # Bazel 7/8 still write local results to a disk-only cache. Limit this
    # invocation to the reusable targets and keep the full root build off it.
    bep="$RUNNER_TEMP/$stage.bep"
    bazel build "${build_flags[@]}" --disk_cache="$BRPC_BAZEL_DISK_CACHE" \
        --build_event_json_file="$bep" -- "${prebuild[@]}"
    if [[ $stage == run ]]; then
        if [[ $profile != gcc-all && $profile != clang-all ]] || ! external_space; then
            rm -rf "$BRPC_BAZEL_DISK_CACHE"
        fi
    fi
    python3 .github/scripts/bazel_snapshot.py bep "$bep"
    if [[ $stage != run || $profile == macos ]]; then
        exit
    fi
fi

case "$profile" in
    gcc-ut|clang-ut|new-pb)
        bazel test --test_output=errors --local_test_jobs=3 "${flags[@]}" "${targets[@]}"
        ;;
    *) bazel build "${build_flags[@]}" -- "${targets[@]}" ;;
esac
