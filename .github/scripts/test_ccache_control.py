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

import contextlib
import io
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest import mock

import ccache_control as cc
import fixed_deps_manifest as deps


class ProfileTest(unittest.TestCase):
    def test_upload_eligibility_in_actions(self):
        actions = Path(__file__).resolve().parents[1] / "actions"
        setup = (actions / "setup-build-cache/action.yml").read_text()
        self.assertIn(
            "SAVE_KEY: >- ${{ github.repository == 'apache/brpc' && github.event_name == 'push' && "
            "github.ref == 'refs/heads/master' && steps.plan.outputs.persist == 'true' && "
            "steps.restore.outputs.cache-hit != 'true' && steps.plan.outputs.key || '' }}",
            " ".join(setup.split()))
        self.assertIn("BRPC_CCACHE_KEY=$SAVE_KEY", setup)

        finish = (actions / "finish-build-cache/action.yml").read_text()
        steps = finish.split("\n    - ")
        show = next(step for step in steps if "ccache --show-stats" in step)
        measure = next(step for step in steps if "ccache_control.py finish" in step)
        self.assertIn("if: always() && env.BRPC_CCACHE_LIMIT != ''\n", show)
        self.assertIn("if: job.status == 'success' && env.BRPC_CCACHE_KEY != ''\n", measure)

    def test_profile_limits_and_opt_in(self):
        ut, persist = cc.policy("clang-unittest-asan", "")
        self.assertTrue(persist)
        default, persist = cc.policy("make-gcc-default", "")
        self.assertTrue(persist)
        self.assertLess(default, ut)
        self.assertLess(max(cc.PERSISTENT.values()), 2048)
        pb = "gcc-make-protobuf-3.5.1"
        fb = "fb-on-make-clang-25.2.10"
        for name in (pb, fb):
            self.assertFalse(cc.policy(name, "")[1])
            self.assertFalse(cc.policy(name, name + "-other")[1])
            self.assertTrue(cc.policy(name, f"{pb}, {fb}")[1])

    @mock.patch.object(cc, "command", side_effect=lambda *args: " ".join(args))
    def test_generation_and_restore_scope(self, command):
        env = dict(PROFILE="cmake-gcc-default", RUNNER_OS="Linux", RUNNER_ARCH="X64",
                   CC="gcc", CXX="g++", CMAKE_LAUNCHER="true", GITHUB_SHA="abc")
        plan = cc.cache_plan(env)
        self.assertRegex(plan["prefix"], r"^brpc-ci-v2-cc-linux-x64-cmake-gcc-default-[0-9a-f]{16}-[0-9a-f]{16}-$")
        self.assertEqual(plan["key"], plan["prefix"] + "abc")
        self.assertEqual(cc.cache_plan(dict(env, GITHUB_SHA="def"))["key"], plan["prefix"] + "def")
        self.assertEqual(cc.cache_plan(dict(env, CC="", CXX="", PROTOC="")),
                         cc.cache_plan(dict(env, CC="clang", CXX="clang++", PROTOC="protoc")))
        for name, value in (("CXX", "clang++"), ("BUILD_OPTIONS", "-DWITH_ASAN=ON"),
                            ("BRPC_DEPS_KEY", "new-installation"), ("CMAKE_LAUNCHER", "false")):
            with self.subTest(name=name):
                self.assertNotEqual(plan["prefix"], cc.cache_plan({**env, name: value})["prefix"])

    @mock.patch.object(cc, "command")
    def test_macos_fingerprints_selected_protoc_and_sdk(self, command):
        versions = {"xcrun": "15.0", "/brew/opt/protobuf@21/bin/protoc": "libprotoc 3.21.12"}
        command.side_effect = lambda exe, *args: versions.get(exe, exe)
        env = dict(PROFILE="compile-with-make-cmake-protobuf21", RUNNER_OS="macOS", RUNNER_ARCH="ARM64",
                   PROTOC="/brew/opt/protobuf@21/bin/protoc", CMAKE_LAUNCHER="false", GITHUB_SHA="abc")
        key = cc.cache_plan(env)["key"]
        self.assertTrue(key.startswith("brpc-ci-v2-cc-macos-arm64-"))
        for tool in versions:
            with mock.patch.dict(versions, {tool: "changed"}):
                self.assertNotEqual(key, cc.cache_plan(env)["key"])


class ResultTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name) / "cache"
        self.snapshot = Path(temp.name) / "before"
        self.snapshot.touch()
        stack = contextlib.ExitStack()
        self.addCleanup(stack.close)
        self.run = stack.enter_context(mock.patch.object(subprocess, "run"))
        self.stats = stack.enter_context(mock.patch.object(cc, "command", return_value="cache_miss\t1\n"))
        stack.enter_context(contextlib.redirect_stdout(io.StringIO()))

    def entry(self, name, size=1, header=b""):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("wb") as f:
            f.write(header)
            f.truncate(size)
        return path

    def save(self, restored=True, limit=16):
        return cc.finish(self.root, self.snapshot, limit, restored)

    @mock.patch.object(cc, "inventory")
    def test_no_save_key_skips_inventory_but_configures_ccache(self, inventory):
        self.snapshot.unlink()
        cc.start(self.root, self.snapshot, 16, save_key="")
        inventory.assert_not_called()
        self.assertFalse(self.snapshot.exists())
        self.assertEqual(self.run.call_args_list, [
            mock.call(["ccache", "--max-size=16Mi"], check=True),
            mock.call(["ccache", "--zero-stats"], check=True)])

    def test_snapshot_before_zero_and_cleanup_before_diff(self):
        old = self.entry("0/1/2abcR")
        cc.start(self.root, self.snapshot, 16, save_key="new-generation")
        self.assertEqual(self.snapshot.read_text(), "012abcR")
        self.assertEqual(self.run.call_args_list, [
            mock.call(["ccache", "--max-size=16Mi"], check=True),
            mock.call(["ccache", "--zero-stats"], check=True)])
        old.unlink()
        self.entry("0/1/2/abcR", 9 * cc.MIB)  # Same hash, different directory depth.
        removed = self.entry("0/1/3abcR", 8 * cc.MIB)
        self.run.side_effect = lambda *args, **kwargs: removed.unlink()
        self.assertFalse(self.save(limit=32))
        self.stats.assert_called_once_with("ccache", "--print-stats")
        self.run.assert_called_with(["ccache", "--cleanup"], check=True)

    def test_zero_miss_never_saves(self):
        self.stats.return_value = "direct_cache_miss 30\ncache_miss\t0\npreprocessed_cache_miss 30\n"
        self.entry("a/b/largeR", 9 * cc.MIB)
        self.assertFalse(self.save(restored=False))
        self.run.assert_called_once_with(["ccache", "--cleanup"], check=True)

    def test_missing_or_invalid_miss_counter(self):
        for data in ("", "direct_cache_miss 11", "cache_miss", "cache_miss unknown"):
            with self.assertRaises(ValueError):
                cc.cache_misses(data)

    def test_first_install_requires_a_real_result(self):
        for name in ("stats", "ccache.conf", "tmp/partialR", "a/b/key.tmp.R", "a/b/keyM", "a/b/stats"):
            self.entry(name)
        self.entry("a/b/emptyR", 0)
        self.assertFalse(self.save(restored=False))
        self.entry("a/b/keyR")
        self.assertTrue(self.save(restored=False))
        self.assertFalse(self.save(restored=True))

    def test_hex_inventory_counts_only_results_but_charges_all_files(self):
        result = b"\xcc\xac\x01\x00"
        self.entry("a/b/01", 4, result)
        self.entry("a/b/c/02", 4, b"\xcc\xac\x00\x00")
        self.entry("a/b/03", 4, b"\xcc\xac\x01\x01")
        self.entry("a/b/04", 3, result)
        self.entry("a/b/05", 4, b"bad\x00")
        ignored = ("a/b/01_00", "a/b/010W", "a/b/stats", "a/b/CACHEDIR.TAG", "a/b/01.tmp")
        for name in ignored:
            self.entry(name, 4, result)
        results, total = cc.inventory(self.root)
        self.assertEqual(results, {"ab01": 4, "abc02": 4})
        self.assertEqual(total, 4 * (4 + len(ignored)) + 3)

    def test_hex_first_install_requires_a_result(self):
        self.entry("1/2/abc", 4, b"\xcc\xac\x01\x01")
        self.assertFalse(self.save(restored=""))
        self.entry("1/2/def", 4, b"\xcc\xac\x01\x00")
        self.assertTrue(self.save(restored=""))

    def test_hex_directory_depth_change_is_not_an_addition(self):
        old = self.entry("1/2/abc", 8 * cc.MIB, b"\xcc\xac\x01\x00")
        cc.start(self.root, self.snapshot, 16, save_key="new-generation")
        self.assertEqual(self.snapshot.read_text(), "12abc")
        (old.parent / "a").mkdir()
        old.rename(old.parent / "a/bc")
        self.assertEqual(cc.inventory(self.root), ({"12abc": 8 * cc.MIB}, 8 * cc.MIB))
        self.assertFalse(self.save())

    def test_exact_file_threshold_after_eviction(self):
        self.entry("a/b/originalR", 9 * cc.MIB)
        cc.start(self.root, self.snapshot, 16, save_key="new-generation")
        (self.root / "a/b/originalR").unlink()
        for number in range(9):
            self.entry(f"a/b/{number}R")
        self.assertFalse(self.save())
        self.entry("a/b/9R")
        self.assertTrue(self.save())

    def test_bytes_and_total_budget_include_different_files(self):
        self.entry("a/b/resultR", 8 * cc.MIB - 1)
        self.assertFalse(self.save())
        self.entry("a/b/otherR")
        self.assertTrue(self.save(limit=8))
        self.entry("a/b/otherM")
        self.assertFalse(self.save(limit=8))
        self.assertFalse(self.save(restored=False, limit=8))


class CcacheSmokeTest(unittest.TestCase):
    def test_first_compile_can_be_saved(self):
        compiler = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        if not shutil.which("ccache") or not compiler:
            self.skipTest("ccache and a C compiler are required")
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            root = work / "cache"
            snapshot = work / "before"
            source = work / "smoke.c"
            source.write_text("int answer(void) { return 42; }\n")
            with mock.patch.dict(os.environ, CCACHE_DIR=str(root)):
                cc.start(root, snapshot, 16, save_key="smoke")
                subprocess.run(["ccache", compiler, "-c", source, "-o", work / "smoke.o"], check=True)
                self.assertTrue(cc.finish(root, snapshot, 16, restored=""))


class ManifestTest(unittest.TestCase):
    def setUp(self):
        self.versions = {}
        patch = mock.patch.object(deps, "command", side_effect=self.command)
        patch.start()
        self.addCleanup(patch.stop)

    def command(self, *args):
        return " ".join(self.versions.get(arg, arg) for arg in args)

    def test_source_pins_and_protobuf_releases(self):
        self.assertEqual(len(deps.SOURCES), 7)
        for url, digest in deps.SOURCES.values():
            self.assertTrue(url.startswith("https://"))
            self.assertRegex(digest, r"^[0-9a-f]{64}$")
        keys = set()
        for tag, version in (("3.5.1", "3.5.1"), ("3.12.4", "3.12.4"), ("21.12", "3.21.12")):
            url, _ = deps.SOURCES["protobuf-" + tag]
            self.assertTrue(url.endswith(f"/v{tag}/protobuf-cpp-{version}.tar.gz"))
            for compiler in ("gcc", "clang"):
                data = deps.manifest("protobuf", compiler, tag)
                self.assertTrue(data["key"].startswith(f"brpc-ci-v2-dep-pb-linux-x64-{compiler}-{tag}-"))
                self.assertTrue(data["prefix"].endswith(f"/protobuf/{compiler}/{tag}"))
                keys.add(data["key"])
        self.assertEqual(len(keys), 6)

    def test_gtest_digest_tracks_names_and_bytes_not_timestamps(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "src").mkdir()
            source = root / "src/gtest.cc"
            source.write_text("initial")
            original = deps.gtest_digest(root)
            os.utime(source, (1, 1))
            self.assertEqual(original, deps.gtest_digest(root))
            source.write_text("changed")
            changed = deps.gtest_digest(root)
            self.assertNotEqual(original, changed)
            source.rename(root / "gtest.cc")
            self.assertNotEqual(changed, deps.gtest_digest(root))

    @mock.patch.object(deps, "gtest_digest", return_value="initial")
    def test_ut_includes_gtest_package_and_sources(self, digest):
        ut = deps.manifest("ut-clang12", "", "")
        self.assertEqual((ut["cc"], ut["cxx"]), ("clang-12", "clang++-12"))
        self.assertTrue(ut["prefix"].endswith("/.cache/brpc-ci/deps/ut-clang12"))
        self.assertTrue(ut["key"].startswith("brpc-ci-v2-dep-ut-linux-x64-clang12-"))
        digest.assert_called_once_with(Path("/usr/src/gtest"))
        with mock.patch.dict(self.versions, {"libgtest-dev": "new package"}):
            self.assertNotEqual(ut, deps.manifest("ut-clang12", "", ""))
        digest.return_value = "changed"
        self.assertNotEqual(ut, deps.manifest("ut-clang12", "", ""))

    def test_common_recipe_does_not_depend_on_the_consumer_or_protobuf(self):
        common = deps.manifest("linux-common", "clang", "")
        self.assertEqual(common["cc"], "gcc")
        self.assertTrue(common["key"].startswith("brpc-ci-v2-dep-linux-common-x64-"))
        self.assertTrue(common["prefix"].endswith("/.cache/brpc-ci/deps/linux-common"))
        with mock.patch.dict(deps.SOURCES, {"protobuf-21.12": ("changed", "changed")}):
            self.assertEqual(common, deps.manifest("linux-common", "gcc", ""))
        with mock.patch.dict(deps.SOURCES, {"thrift": ("changed", "changed")}):
            self.assertNotEqual(common, deps.manifest("linux-common", "gcc", ""))
        for tool in ("cmake", "g++", "libevent-dev"):
            with mock.patch.dict(self.versions, {tool: "updated"}):
                self.assertNotEqual(common, deps.manifest("linux-common", "gcc", ""))


if __name__ == "__main__":
    unittest.main()
