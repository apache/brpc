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

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

import ci_path_filter as ci


WORKFLOWS = Path(__file__).resolve().parents[1] / "workflows"
MAC21 = "compile-with-make-cmake-protobuf21"
CMAKE = {"compile-with-cmake", MAC21, "compile-with-make-cmake-protobuf29"}
OPTIONS = {"gcc-compile-with-bazel-all-options", "clang-compile-with-bazel-all-options"}
BAZEL_UT = {"gcc-unittest-with-bazel", "clang-unittest-with-bazel",
            "clang-unittest-bazel-with-babylon-and-new-pb", "rdma-unittest"}
UT = BAZEL_UT | {"clang-unittest", "clang-unittest-asan"}
BAZEL = BAZEL_UT | OPTIONS | {"compile-with-bazel"}


class RoutingTest(unittest.TestCase):
    def test_consumers(self):
        cases = [
            (set(), ["README.md", "docs/a/b.png", ".asf.yaml", "NOTICE", "test/a.md",
                     "example/cmake/help.md", "tools/README.md"]),
            (CMAKE, ["example/cmake/CMakeLists.txt", "test/cmake_link_dependencies/a.cpp",
                     "tools/BUILD", "tools/pprof", "tools/trackme_server/server.cpp"]),
            (BAZEL, ["LICENSE", "example/build_with_bazel_module/MODULE.bazel",
                     "example/build_with_bazel_module/.bazelrc",
                     "example/build_with_bazel_module/.bazelversion"]),
            (BAZEL | UT, ["test/BUILD.bazel"]),
            (OPTIONS, ["example/echo_c++/client.cpp", "example/build_with_bazel_module/BUILD"]),
            (UT | OPTIONS, ["test/brpc_flatbuffers_rdma_unittest.cpp", "test/brpc_rdma_test_flags.h",
                            "test/flatbuffers_message.fbs", "test/root_runfiles.bzl"]),
            (UT, ["test/foo_unittest.cpp", "test/subdir/helper.bzl", "test/run_tests.sh"]),
            ({MAC21}, ["homebrew-formula/protobuf@21.rb"]),
            (ci.ALL, ["tools/get_brpc_revision.sh", "tools/print_gcc_version.sh", "RELEASE_VERSION",
                      "src/a.cpp", "bazel/a.bzl", "registry/a", "cmake/a.cmake", ".github/a.yml",
                      "Makefile", "CMakeLists.txt", "BUILD.bazel", "other/new", "new-file"]),
        ]
        for jobs, paths in cases:
            for path in paths:
                with self.subTest(path=path):
                    self.assertEqual(ci.jobs_for(path), jobs)

    @mock.patch.dict(os.environ, GITHUB_EVENT_NAME="pull_request")
    @mock.patch.object(ci, "changed_paths")
    def test_union(self, changed):
        for paths, expected in [
                (["docs/img.png", "test/help.md"], set()),
                (["README.md", "test/a.cpp", "example/b.cpp", "homebrew-formula/protobuf@21.rb"],
                 UT | OPTIONS | {MAC21}),
                ([f"test/{i}.cpp" for i in range(300)] + ["tools/server.cpp"], UT | CMAKE),
                (["tools/a", "test/a.cpp", "src/b.cpp"], ci.ALL)]:
            changed.return_value = paths
            self.assertEqual({job for job in ci.ALL if ci.should_run(job)}, expected)

    @mock.patch.object(ci, "changed_paths")
    def test_only_pull_requests_inspect_git(self, changed):
        for event in ("push", "workflow_dispatch", "schedule", "pull_request_target"):
            with mock.patch.dict(os.environ, GITHUB_EVENT_NAME=event):
                self.assertTrue(ci.should_run("compile-with-make"))
        changed.assert_not_called()

    @mock.patch("builtins.print", mock.Mock())
    @mock.patch.dict(os.environ, GITHUB_EVENT_NAME="pull_request", GITHUB_EVENT_PATH="")
    def test_diff_errors_and_empty_changes_run_all(self):
        for results in (["base"], ["base head third"], ["head head", b"docs/a\0"], ["base head", b""],
                        [OSError("git")], ["base head", subprocess.CalledProcessError(1, "git")]):
            with self.subTest(results=results), mock.patch.object(subprocess, "check_output",
                                                                 side_effect=results):
                self.assertTrue(ci.should_run("compile-with-make"))


class MergeTest(unittest.TestCase):
    def test_shallow_merge_move_and_deletion(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        repo = root / "origin"
        repo.mkdir()

        def git(*args):
            return subprocess.check_output(["git", "-c", "user.name=CI", "-c", "user.email=ci@example.org",
                                            "-c", "commit.gpgsign=false", *args], cwd=repo, text=True).strip()

        git("init", "-q", "-b", "base")
        for directory in ("example", "test", "tools"):
            (repo / directory).mkdir()
        (repo / "example/a.cpp").write_text("move")
        (repo / "test/a.cpp").write_text("delete")
        git("add", ".")
        git("commit", "-qm", "base")
        event_base = git("rev-parse", "HEAD")
        git("checkout", "-qb", "pr")
        (repo / "example/a.cpp").rename(repo / "tools/name\nwith spaces.cpp")
        (repo / "test/a.cpp").unlink()
        git("add", "-A")
        git("commit", "-qm", "pr")
        head = git("rev-parse", "HEAD")
        git("checkout", "-q", "base")
        # A base-only change would trigger every job if diffed against the stale event SHA.
        (repo / "Makefile").write_text("# base only\n")
        git("add", "Makefile")
        git("commit", "-qm", "advance base")
        base = git("rev-parse", "HEAD")
        git("merge", "-q", "--no-ff", "-m", "merge", "pr")
        checkout = root / "checkout"
        git("clone", "-q", "--depth=2", repo.as_uri(), checkout)
        event = root / "event.json"
        output = root / "output"

        def check(job, expected):
            output.write_text("")
            env = dict(os.environ, GITHUB_EVENT_NAME="pull_request", GITHUB_JOB=job,
                       GITHUB_EVENT_PATH=str(event), GITHUB_OUTPUT=str(output))
            log = subprocess.check_output([sys.executable, ci.__file__], cwd=checkout, env=env, text=True)
            self.assertEqual(f"Skipping {job} because no changed paths match" in log, expected == "false")
            self.assertEqual(output.read_text(), f"should-run={expected}\n")

        def payload(first, second):
            event.write_text(json.dumps({"pull_request": {"base": {"sha": first},
                                                          "head": {"sha": second}}}))

        payload(event_base, head)
        check("gcc-compile-with-bazel-all-options", "true")
        check("clang-unittest", "true")
        check("compile-with-cmake", "true")
        check("compile-with-make", "false")
        payload(base, head)
        check("compile-with-make", "false")
        payload(base, event_base)
        check("compile-with-make", "true")
        event.write_text("{")
        check("compile-with-make", "true")
        payload(base, head)
        git("-C", checkout, "fetch", "-q", "--depth=1", "origin")
        check("compile-with-make", "true")


class WorkflowTest(unittest.TestCase):
    def test_trigger_paths(self):
        ignored = ["**.md", "docs/**", ".asf.yaml", "NOTICE"]
        expected = ["    branches: [ master ]", "    paths-ignore:",
                    *(f"      - '{path}'" for path in ignored)]
        for system in ("linux", "macos"):
            workflow = (WORKFLOWS / f"ci-{system}.yml").read_text()
            push, pr = workflow.split("\n  push:\n")[1].split("\nenv:")[0].split("\n  pull_request:\n")
            for event in (push, pr):
                self.assertEqual(event.splitlines(), expected)

    def test_every_job_gates_all_steps_after_checkout_and_filter(self):
        jobs = set()
        guard = "steps.filter.outputs.should-run == 'true'"
        for system in ("linux", "macos"):
            workflow = (WORKFLOWS / f"ci-{system}.yml").read_text()
            self.assertNotIn("needs:", workflow)
            sections = re.split(r"^  ([\w-]+):\n", workflow.split("\njobs:\n")[1], flags=re.M)
            for job, body in zip(sections[1::2], sections[2::2]):
                with self.subTest(job=job):
                    jobs.add(job)
                    steps = re.split(r"^ {4,6}- ", body.split("\n    steps:\n")[1], flags=re.M)[1:]
                    self.assertGreater(len(steps), 2)
                    self.assertEqual(" ".join(steps[0].split()), "uses: actions/checkout@v7.0.1 "
                                     "with: fetch-depth: ${{ github.event_name == 'pull_request' && 2 || 1 }}")
                    self.assertEqual(" ".join(steps[1].split()),
                                     "id: filter run: python3 .github/scripts/ci_path_filter.py")
                    for step in steps[2:]:
                        cleanup = "actions/finish-build-cache" in step or "Show Soft-RoCE diagnostics" in step
                        expected = ("always() && " if cleanup else "") + guard
                        self.assertEqual(re.findall(r"^ +if: (.*)$", step, re.M), [expected], step)
        self.assertEqual(jobs, ci.ALL)


if __name__ == "__main__":
    unittest.main()
