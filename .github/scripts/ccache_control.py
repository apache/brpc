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

"""Select a CI ccache profile and measure useful additions after cleanup."""

import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys


MIB = 1024 * 1024

# MiB per generation. Reserve remote storage for the two UT jobs (P0)
# and the Make/CMake compiler builds (P1). Other profiles can opt in by name
# via the comma-separated BRPC_CCACHE_EXTRA_PROFILES repository variable.
PERSISTENT = {
    "clang-unittest": 1024,
    "clang-unittest-asan": 1280,
    "make-gcc-default": 128,
    "make-clang-default": 128,
    "make-gcc-all-options": 192,
    "make-clang-all-options": 192,
    "cmake-gcc-default": 192,
    "cmake-clang-default": 192,
    "cmake-gcc-all-options": 320,
    "cmake-clang-all-options": 320,
    "compile-with-make-cmake-protobuf21": 512,
    "compile-with-make-cmake-protobuf29": 512,
}


def policy(profile, extra):
    if profile in PERSISTENT:
        return PERSISTENT[profile], True
    limit = 512 if profile.startswith("fb-on-") else 256
    return limit, profile in extra.replace(",", " ").split()


def digest(*fields):
    return hashlib.sha256("\0".join(fields).encode()).hexdigest()[:16]


def command(*args):
    return subprocess.check_output(args, text=True).strip()


def cache_plan(env):
    profile = env["PROFILE"]
    system = env["RUNNER_OS"].lower()
    arch = env["RUNNER_ARCH"].lower()
    limit, persist = policy(profile, env.get("BRPC_CCACHE_EXTRA_PROFILES", ""))
    toolchain = [command(env.get("CC") or "clang", "--version"),
                 command(env.get("CXX") or "clang++", "--version"),
                 command("ccache", "--version"),
                 command(env.get("PROTOC") or "protoc", "--version")]
    if system == "macos":
        toolchain.append(command("xcrun", "--show-sdk-version"))
    else:
        toolchain.append(command("dpkg-query", "-W", "libc6-dev"))
    tcid = digest(*toolchain)
    recipe = digest(env.get("BRPC_DEPS_KEY", ""), env.get("BUILD_OPTIONS", ""),
                    env["CMAKE_LAUNCHER"])
    prefix = f"brpc-ci-v2-cc-{system}-{arch}-{profile}-{tcid}-{recipe}-"
    return dict(prefix=prefix, key=prefix + env["GITHUB_SHA"], limit=limit,
                persist=str(persist).lower())


def inventory(root):
    """Index Results by digest across directory depths and count bytes for all files."""
    results = {}
    total = 0
    for directory, _, files in os.walk(root):
        for name in files:
            path = Path(directory) / name
            size = path.stat().st_size
            total += size
            relative = path.relative_to(root).as_posix()
            if not size or not re.fullmatch(r"(?:[0-9a-f]/){2,}(?:[0-9a-z]+R|[0-9a-f]+)", relative):
                continue
            # Before 4.13 the R suffix identifies Results. Hex entries use
            # a two-byte magic, a format version and an entry type (0 = Result).
            if not name.endswith("R"):
                with path.open("rb") as f:
                    header = f.read(4)
                if len(header) != 4 or header[:2] != b"\xcc\xac" or header[3] != 0:
                    continue
            results[relative.replace("/", "")] = size
    return results, total


def cache_misses(stats):
    match = re.search(r"^cache_miss[ \t]+([0-9]+)$", stats, re.MULTILINE)
    if not match:
        raise ValueError("ccache --print-stats did not report cache_miss")
    return int(match.group(1))


def start(root, snapshot, limit, save_key):
    subprocess.run(["ccache", f"--max-size={limit}Mi"], check=True)
    if save_key:
        results, _ = inventory(root)
        snapshot.write_text("\n".join(results))
    subprocess.run(["ccache", "--zero-stats"], check=True)


def finish(root, snapshot, limit, restored):
    before = set(snapshot.read_text().splitlines())
    misses = cache_misses(command("ccache", "--print-stats"))
    subprocess.run(["ccache", "--cleanup"], check=True)
    results, total = inventory(root)
    added = results.keys() - before
    size = sum(results[key] for key in added)
    print(f"ccache: {misses} misses, {len(added)} new results ({size} bytes), "
          f"{total} bytes after cleanup, limit {limit} MiB")
    first = not restored and not before
    return (misses > 0 and total <= limit * MIB and len(added) > 0 and
            (first or len(added) >= 10 or size >= 8 * MIB))


def main():
    mode = sys.argv[1]
    if mode == "plan":
        for key, value in cache_plan(os.environ).items():
            print(f"{key}={value}")
        return
    root = Path(os.environ["CCACHE_DIR"])
    snapshot = Path(os.environ["RUNNER_TEMP"]) / "brpc-ccache-before"
    limit = int(os.environ["BRPC_CCACHE_LIMIT"])
    if mode == "start":
        start(root, snapshot, limit, os.environ.get("SAVE_KEY"))
    elif mode == "finish":
        save = finish(root, snapshot, limit, os.environ.get("BRPC_CCACHE_RESTORED"))
        with open(os.environ["GITHUB_OUTPUT"], "a") as output:
            print("save=" + str(save).lower(), file=output)


if __name__ == "__main__":
    main()
