#!/usr/bin/env python3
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

"""Select CI jobs from the changes introduced by a pull request merge."""

import json
import os
import subprocess


CMAKE = {"compile-with-cmake", "compile-with-make-cmake-protobuf21",
         "compile-with-make-cmake-protobuf29"}
ALL_OPTIONS = {"gcc-compile-with-bazel-all-options", "clang-compile-with-bazel-all-options"}
BAZEL_TESTS = {"gcc-unittest-with-bazel", "clang-unittest-with-bazel",
               "clang-unittest-bazel-with-babylon-and-new-pb", "rdma-unittest"}
TESTS = BAZEL_TESTS | {"clang-unittest", "clang-unittest-asan"}
BAZEL = BAZEL_TESTS | ALL_OPTIONS | {"compile-with-bazel"}
ALL = CMAKE | TESTS | BAZEL | {"compile-with-make", "compile-with-make-protobuf"}


def jobs_for(path):
    if path.endswith(".md") or path.startswith("docs/") or path in (".asf.yaml", "NOTICE"):
        return set()
    if path.startswith(("example/cmake/", "test/cmake_link_dependencies/")):
        return CMAKE
    # These inputs also contribute to the shared Bazel cache keys.
    if path in ("LICENSE", "example/build_with_bazel_module/MODULE.bazel",
                "example/build_with_bazel_module/.bazelrc",
                "example/build_with_bazel_module/.bazelversion"):
        return BAZEL
    if path == "test/BUILD.bazel":
        return BAZEL | TESTS
    if path.startswith("example/"):
        return ALL_OPTIONS
    if path.startswith("test/"):
        # Both all-options builds include //test:brpc_flatbuffers_rdma_unittest.
        if path in ("test/brpc_flatbuffers_rdma_unittest.cpp", "test/brpc_rdma_test_flags.h",
                    "test/flatbuffers_message.fbs") or (path.count("/") == 1 and path.endswith(".bzl")):
            return TESTS | ALL_OPTIONS
        return TESTS
    if path in ("tools/get_brpc_revision.sh", "tools/print_gcc_version.sh"):
        return ALL
    if path.startswith("tools/"):
        return CMAKE
    if path == "homebrew-formula/protobuf@21.rb":
        return {"compile-with-make-cmake-protobuf21"}
    return ALL


def changed_paths():
    parents = subprocess.check_output(["git", "log", "-1", "--format=%P"], text=True).split()
    if len(parents) != 2 or parents[0] == parents[1]:
        raise ValueError("expected a PR merge with two distinct parents")
    event = os.getenv("GITHUB_EVENT_PATH")
    if event:
        with open(event) as stream:
            pr = json.load(stream)["pull_request"]
        # GitHub can regenerate the merge against a newer base while the job is queued.
        if parents[1] != pr["head"]["sha"]:
            raise ValueError("second merge parent does not match the PR head")

    # Count both sides of moves, including moves out of a build directory.
    diff = subprocess.check_output(["git", "diff", "--no-renames", "--name-only", "-z",
                                    "HEAD^1", "HEAD", "--"])
    return os.fsdecode(diff).split("\0")[:-1]


def should_run(job):
    if os.getenv("GITHUB_EVENT_NAME") != "pull_request":
        return True
    try:
        paths = changed_paths()
    except (OSError, subprocess.CalledProcessError, ValueError, KeyError, TypeError) as error:
        print(f"::notice::Running all jobs because the PR diff is unavailable ({error})")
        return True
    return not paths or any(job in jobs_for(path) for path in paths)


if __name__ == "__main__":
    job = os.environ["GITHUB_JOB"]
    run = should_run(job)
    if not run:
        print(f"Skipping {job} because no changed paths match")
    with open(os.environ["GITHUB_OUTPUT"], "a") as output:
        print(f"should-run={str(run).lower()}", file=output)
