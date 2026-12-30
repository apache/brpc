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

"""Pinned Linux sources and installation cache identities for Make and CMake."""

import hashlib
from pathlib import Path
import subprocess
import sys


# lts_2022_06_23, also tagged 20220623.2.
ABSEIL = "053d842fa6c55ee103057b3c325b1923fd5d67d2"
SOURCES = {
    "abseil": (
        f"https://codeload.github.com/abseil/abseil-cpp/tar.gz/{ABSEIL}",
        "dcec3edf8fc5a596668232b423f4e5291a887818f66e56330159123137cdc72e"),
    "libunwind": (
        "https://github.com/libunwind/libunwind/releases/download/v1.8.1/libunwind-1.8.1.tar.gz",
        "ddf0e32dd5fafe5283198d37e4bf9decf7ba1770b6e7e006c33e6df79e6a6157"),
    "gperftools": (
        "https://github.com/gperftools/gperftools/releases/download/gperftools-2.16/gperftools-2.16.tar.gz",
        "f12624af5c5987f2cc830ee534f754c3c5961eec08004c26a8b80de015cf056f"),
    "thrift": (
        "https://archive.apache.org/dist/thrift/0.11.0/thrift-0.11.0.tar.gz",
        "c4ad38b6cb4a3498310d405a91fef37b9a8e79a50cd0968148ee2524d2fa60c2"),
}
# Release tag -> C++ version, SHA-256 of the protobuf-cpp release archive.
PROTOBUF = {
    "3.5.1": ("3.5.1", "c28dba8782da2cfea1e11c61d335958c31a9c1bc553063546af9cbe98f204092"),
    "3.12.4": ("3.12.4", "ccfbaaba52f67e0e6536a05f3df3f6618620d255513cfca3a07f5935b624e26b"),
    "21.12": ("3.21.12", "4eab9b524aa5913c6fffb20b2a8abf5ef7f95a80bc0701f3a6dbb4c607f73460"),
}
for tag, (version, sha256) in PROTOBUF.items():
    SOURCES[f"protobuf-{tag}"] = (
        f"https://github.com/protocolbuffers/protobuf/releases/download/v{tag}/protobuf-cpp-{version}.tar.gz",
        sha256)


def gtest_digest(root):
    digest = hashlib.sha256()
    for path in sorted(root.rglob("*")):
        if path.is_file():
            digest.update(str(path.relative_to(root)).encode() + b"\0")
            digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest()


def command(*args):
    return subprocess.check_output(args, text=True).strip()


def manifest(profile, compiler, version):
    packages = ["libc6-dev"]
    if profile == "ut-clang12":
        name = "ut-linux-x64-clang12"
        cc, cxx = "clang-12", "clang++-12"
        sources = ["libunwind", "gperftools", "abseil"]
        packages.append("libgtest-dev")
    elif profile == "linux-common":
        name = "linux-common-x64"
        cc, cxx = "gcc", "g++"
        sources = ["thrift", "abseil"]
        packages += ["libboost-dev", "libevent-dev", "libssl-dev"]
    elif profile == "protobuf":
        name = f"pb-linux-x64-{compiler}-{version}"
        cc, cxx = compiler, {"gcc": "g++", "clang": "clang++"}[compiler]
        sources = [f"protobuf-{version}"]
        profile = f"protobuf/{compiler}/{version}"
    else:
        raise ValueError(f"Unknown dependency profile: {profile}")

    prefix = Path.home() / ".cache/brpc-ci/deps" / profile
    recipe = hashlib.sha256(Path(__file__).with_name("build_fixed_deps.sh").read_bytes())
    inputs = [str(prefix), command(cc, "--version"), command(cxx, "--version"),
              command("dpkg-query", "-W", *packages)]
    if "abseil" in sources:
        inputs.append(command("cmake", "--version"))
    if profile == "ut-clang12":
        inputs.append(gtest_digest(Path("/usr/src/gtest")))
    for source in sources:
        inputs.extend(SOURCES[source])
    recipe.update("\0".join(inputs).encode())
    return dict(key=f"brpc-ci-v2-dep-{name}-{recipe.hexdigest()[:16]}",
                prefix=str(prefix), cc=cc, cxx=cxx)


if __name__ == "__main__":
    if sys.argv[1] == "source":
        print(*SOURCES[sys.argv[2]])
    else:
        for key, value in manifest(*sys.argv[1:]).items():
            print(f"{key}={value}")
