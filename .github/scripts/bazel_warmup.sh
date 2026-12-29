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

[[ ${CACHE_MODE:-} == write ]] || exit 0

# Measure a streaming archive without keeping a second copy on the runner.
# Allow for tar headers and differences from actions/cache's compressor.
admit() {
    local kind=$1 limit=$2 bytes
    shift 2
    if command -v zstd >/dev/null; then
        bytes=$(tar -C "$HOME/.cache" -cf - "$@" | zstd -T0 -qc | wc -c)
    else
        bytes=$(tar -C "$HOME/.cache" -czf - "$@" | wc -c)
    fi
    echo "$kind archive estimate $bytes bytes, reservation $limit MB" >> "$GITHUB_STEP_SUMMARY"
    if (( bytes * 105 / 100 + 1000000 <= limit * 1000000 )); then
        echo "$kind=true" >> "$GITHUB_OUTPUT"
    else
        echo "::notice::Skipping $kind archive over budget"
    fi
}

if [[ $LAYER == downloads ]]; then
    if (( REPO_MB )); then
        .github/scripts/bazel_ci.sh downloads
        python3 .github/scripts/bazel_cache_policy.py save-locks
        # Bazel 8 also stores extracted trees here. Keep just the downloads.
        rm -rf "$HOME/.cache/bazel-repository/contents"
        admit repo "$REPO_MB" bazel-repository brpc-ci/bazel/locks
    else
        .github/scripts/bazel_ci.sh --version
    fi
    if (( BAZELISK_MB )); then
        admit bazelisk "$BAZELISK_MB" brpc-ci/bazel/bazelisk
    fi
elif [[ -n $BRPC_BAZEL_DISK_CACHE ]]; then
    .github/scripts/bazel_ci.sh "$LAYER"
    if [[ $LAYER == vendor ]]; then
        python3 .github/scripts/bazel_snapshot.py pack vendor "$VENDOR_PREFIX"
    else
        python3 .github/scripts/bazel_snapshot.py pack core "$CORE_PREFIX" "$SOURCE_ID"
    fi
    admit snapshot "$BUDGET_MB" "brpc-ci/bazel/$LAYER"
else
    echo "::notice::Skipping $LAYER publication due to low space or unavailable parent"
fi
