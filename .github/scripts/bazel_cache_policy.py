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

"""Keys and limits shared by the planner, producers and consumers."""

import ast
from dataclasses import dataclass
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys

MB = 1_000_000
RESIDENT_MB, ROTATION_MB, HEADROOM_MB = 7500, 1500, 1000
ROUND_MB = 700
LIMIT_MB = {"bazelisk": 90, "repo": 610, "vendor": 700, "core": 350}
PROFILES = ("gcc-ut", "clang-ut", "new-pb", "macos", "gcc-all", "clang-all",
            "rdma", "flatbuffers")
NEW_BAZEL, NEW_PROTOBUF = "8.3.1", "35.1"
EXAMPLE = Path("example/build_with_bazel_module")
DEPS = (".bazelversion", ".bazelrc", "MODULE.bazel", "WORKSPACE", "WORKSPACE.bzlmod",
        "registry/**/*", "bazel/third_party/**/*",
        *(str(EXAMPLE / name) for name in ("MODULE.bazel", ".bazelrc", ".bazelversion")))


def protobuf_versions(module):
    for stmt in ast.parse(module).body:
        if not isinstance(stmt, ast.Expr) or not isinstance(stmt.value, ast.Call):
            continue
        call = stmt.value
        if not isinstance(call.func, ast.Name) or call.func.id != "bazel_dep":
            continue
        strings = {kw.arg: kw.value for kw in call.keywords
                   if isinstance(kw.value, ast.Constant) and isinstance(kw.value.value, str)}
        if "name" in strings and strings["name"].value == "protobuf" and "version" in strings:
            yield strings["version"]


def override(module, version):
    versions = list(protobuf_versions(module))
    if len(versions) != 1:
        raise ValueError(f"expected one protobuf dependency at version {version}")
    node = versions[0]
    # AST column offsets count UTF-8 bytes. Leave comments and formatting intact.
    source = module.encode()
    lines = source.splitlines(keepends=True)
    start = sum(map(len, lines[:node.lineno - 1])) + node.col_offset
    end = sum(map(len, lines[:node.end_lineno - 1])) + node.end_col_offset
    quote = source[end - 1:end]
    return (source[:start] + quote + version.encode() + quote + source[end:]).decode()


def digest(data):
    return hashlib.sha256(data).hexdigest()[:24]


def deps_hash(root, bazel, protobuf, *, override_pb=False):
    # Simulate the new-pb checkout without modifying the planner's workspace.
    h = hashlib.sha256(f"{bazel}\0{protobuf}\0".encode())
    for pattern in DEPS:
        for path in sorted(root.glob(pattern)):
            if path.is_file():
                data = (override(path.read_text(), protobuf).encode()
                        if override_pb and path == root / "MODULE.bazel" else path.read_bytes())
                h.update(str(path.relative_to(root)).encode() + b"\0" + hashlib.sha256(data).digest())
    return h.hexdigest()


@dataclass(frozen=True)
class Keys:
    profile: str
    compiler: str
    domain: str
    bazelisk: str
    repo_prefix: str
    deps: str
    recipe: str
    source: str

    @property
    def repo(self):
        return self.repo_prefix + self.deps

    @property
    def vendor_prefix(self):
        return f"brpc-ci-v2-bz-v-{self.domain}-{self.recipe}-"

    @property
    def core_base(self):
        return f"brpc-ci-v2-bz-c-{self.domain}-"

    def core_prefix(self, vendor_id):
        return f"{self.core_base}{vendor_id}-{self.profile}-"


def compiler_for(profile):
    return "clang" if profile.startswith("clang") or profile in ("new-pb", "macos") else "gcc"


def keys(profile, os_name, arch, bazel="", protobuf=""):
    bazel = bazel or Path(".bazelversion").read_text().strip()
    override_pb = profile == "new-pb" and bool(protobuf)
    if not protobuf:
        node = next(protobuf_versions(Path("MODULE.bazel").read_text()), None)
        protobuf = node.value if node else "default"
    deps = deps_hash(Path("."), bazel, protobuf, override_pb=override_pb)
    platform = f"{os_name}-{arch}"
    compiler = compiler_for(profile)
    versions = f"b{bazel}-pb{protobuf}"
    # All profiles of a compiler share its external libraries. Clang's
    # auto-configured @local_config_cc//:module.modulemap lists every header
    # under /usr/include, so Linux Clang snapshots depend on the system header
    # set installed before warmup.
    system_headers = b"\0libibverbs-dev" if os_name == "Linux" and compiler == "clang" else b""
    recipe = digest(deps.encode() + Path(".github/scripts/bazel_ci.sh").read_bytes() + system_headers)
    source = digest(subprocess.check_output(
        ["git", "ls-files", "--stage", "-z", "--", "src", "BUILD.bazel", "bazel", "test/BUILD.bazel"]))
    return Keys(profile, compiler, f"{platform}-{compiler}-{versions}",
                f"brpc-ci-v2-bazelisk-{platform}-{bazel}",
                f"brpc-ci-v2-repo-{platform}-{versions}-", deps, recipe, source)


def planned_keys():
    for profile in PROFILES:
        if profile == "macos":
            yield keys(profile, "macOS", "ARM64")
        elif profile == "new-pb":
            yield keys(profile, "Linux", "X64", NEW_BAZEL, NEW_PROTOBUF)
        else:
            yield keys(profile, "Linux", "X64")


def configure(profile, cache_mode="read"):
    bazel = os.getenv("USE_BAZEL_VERSION")
    compiler = compiler_for(profile)
    # .bazelrc passes these through to actions. Exclude runner-specific
    # tool directories while keeping the installed Bazelisk on PATH.
    dirs = [str(Path(shutil.which("bazel")).parent), "/usr/local/bin", "/usr/bin",
            "/bin", "/usr/sbin", "/sbin"]
    if os.environ["RUNNER_OS"] == "macOS":
        dirs.insert(0, "/opt/homebrew/bin")
    with open(os.environ["GITHUB_ENV"], "a") as env:
        print(f"PATH={os.pathsep.join(dict.fromkeys(dirs))}", file=env)
        print(f"CC={compiler}\nCXX={'clang++' if compiler == 'clang' else 'g++'}", file=env)
        print(f"BRPC_BAZEL_PROFILE={profile}", file=env)
        if bazel:
            print(f"USE_BAZEL_VERSION={bazel}", file=env)
        if cache_mode == "none":
            return
        for suffix in ("", "_LINUX", "_DARWIN"):
            print(f"BAZELISK_HOME{suffix}={Path.home()}/.cache/brpc-ci/bazel/bazelisk", file=env)

    k = keys(profile, os.environ["RUNNER_OS"], os.environ["RUNNER_ARCH"],
             bazel, os.getenv("TEST_PROTOBUF_VERSION"))
    with open(os.environ["GITHUB_OUTPUT"], "a") as out:
        print(f"bazelisk-key={k.bazelisk}\nrepo-prefix={k.repo_prefix}\nrepo-key={k.repo}", file=out)
        print(f"vendor-prefix={k.vendor_prefix}\nsource-id={k.source}\ncore-base={k.core_base}", file=out)


def locks(save):
    directory = Path.home() / ".cache/brpc-ci/bazel/locks"
    roots = (Path("."),) if os.getenv("BRPC_BAZEL_PROFILE") in ("new-pb", "macos") else (Path("."), EXAMPLE)
    for root in roots:
        workspace = root / "MODULE.bazel.lock"
        cached = directory / workspace
        if save:
            cached.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(workspace, cached)
        elif cached.is_file():
            shutil.copyfile(cached, workspace)


if __name__ == "__main__":
    command = sys.argv[1]
    if command == "override":
        module = Path("MODULE.bazel")
        module.write_text(override(module.read_text(), os.environ["TEST_PROTOBUF_VERSION"]))
    elif command == "configure":
        configure(*sys.argv[2:])
    elif command in ("save-locks", "restore-locks"):
        locks(command == "save-locks")
