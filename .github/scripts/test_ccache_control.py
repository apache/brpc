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
import re
import shutil
import subprocess
import tempfile
import unittest
from unittest import mock

import ccache_control as cc
import ci_cache_gc as gc
import fixed_deps_manifest as deps


class ProfileTest(unittest.TestCase):
    def test_upload_eligibility_in_actions(self):
        actions = Path(__file__).resolve().parents[1] / "actions"
        setup = (actions / "setup-build-cache/action.yml").read_text()
        restore = next(step for step in setup.split("\n    - ") if "Restore ccache" in step)
        self.assertIn("if: inputs.kind == 'ccache' && steps.plan.outputs.persist == 'true'", restore)
        self.assertIn("key: ${{ steps.plan.outputs.key }}", restore)
        self.assertIn("restore-keys: ${{ steps.plan.outputs.prefix }}", restore)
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
        key = cc.cache_plan(dict(env, GITHUB_SHA="0ab9" * 10))["key"]
        self.assertEqual(gc.slot(key), plan["prefix"][:-1])
        for suffix in ("abc", "a" * 39, "a" * 41, "g" * 40, "A" * 40):
            key = plan["prefix"] + suffix
            self.assertEqual(gc.slot(key), key)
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


class ProtobufBuildTest(unittest.TestCase):
    github = Path(__file__).resolve().parents[1]
    versions = (("3.5.1", "3.5.1"), ("3.12.4", "3.12.4"), ("21.12", "3.21.12"))

    def action(self, name):
        return (self.github / "actions" / name / "action.yml").read_text()

    def test_one_job_per_compiler_and_all_outcomes_reported(self):
        workflow = (self.github / "workflows/ci-linux.yml").read_text()
        job = re.split(r"\n  \S", workflow.split("\n  compile-with-make-protobuf:\n")[1], maxsplit=1)[0]
        self.assertIn("fail-fast: false", job)
        self.assertEqual(re.findall(r"- compiler: (\S+)\s+cxx: (\S+)", job), [("gcc", "g++"), ("clang", "clang++")])
        self.assertEqual(job.count("actions/install-essential-dependencies"), 1)
        self.assertNotIn("actions/finish-build-cache", job)
        steps = job.split("\n    - ")
        builds = [step for step in steps if "actions/compile-with-make-protobuf" in step]
        self.assertEqual(len(builds), 3)
        ids = []
        for step, (tag, version) in zip(builds, self.versions):
            self.assertIn("continue-on-error: true", step)
            self.assertIn("compiler: ${{ matrix.compiler }}", step)
            self.assertEqual(step.split("protobuf-version: ")[1].split()[0].strip("'"), tag)
            self.assertIn(f"protobuf-cpp-version: {version}", step)
            ids.append(step.split("id: ")[1].split()[0])

        for failed in (None, *ids):
            with self.subTest(failed=failed), tempfile.TemporaryDirectory() as directory:
                summary = Path(directory) / "summary"
                script = steps[-1].split("run: |")[1]
                expected = []
                for step_id, (tag, _) in zip(ids, self.versions):
                    outcome = "failure" if step_id == failed else "success"
                    script = script.replace("${{ steps." + step_id + ".outcome }}", outcome)
                    expected.append(f"- Protobuf {tag} {outcome}")
                result = subprocess.run(["bash", "-ec", script], capture_output=True, text=True,
                                        env=dict(os.environ, GITHUB_STEP_SUMMARY=str(summary)))
                self.assertEqual(result.returncode, int(failed is not None), result.stderr)
                self.assertEqual(summary.read_text().splitlines(), expected)

    def test_per_version_cache_lifecycle(self):
        fixed = self.action("setup-fixed-deps")
        self.assertIn("default: 'true'", fixed.split("\n  activate:")[1].split("\noutputs:")[0])
        self.assertIn("if: inputs.activate == 'true'", fixed.split("\n    - ")[-1])
        self.assertIn("value: ${{ steps.deps.outputs.key }}", fixed)
        self.assertIn("value: ${{ steps.deps.outputs.prefix }}", fixed)
        _, clean, deps_step, setup, build, stats, finish = self.action("compile-with-make-protobuf").split("\n  - ")
        self.assertIn("git clean", clean)
        self.assertIn("actions/setup-fixed-deps", deps_step)
        self.assertIn("activate: 'false'", deps_step)
        self.assertIn("actions/setup-build-cache", setup)
        self.assertIn("cache-key: ${{ inputs.compiler }}-make-protobuf-${{ inputs.protobuf-version }}", setup)
        self.assertIn("BRPC_DEPS_KEY: ${{ steps.deps.outputs.key }}", setup)
        self.assertIn("PROTOBUF_PREFIX: ${{ steps.deps.outputs.prefix }}", setup)
        self.assertIn("actions/compile-with-make", build)
        self.assertIn("id: build", build)
        self.assertIn("BRPC_DEPS_PREFIX: ${{ steps.deps.outputs.prefix }}", build)
        self.assertIn("BRPC_DEPS_KEY: ${{ steps.deps.outputs.key }}", build)
        # The implicit success() gate applies within this version, before continue-on-error.
        self.assertNotIn("continue-on-error", build)
        self.assertIn("if: failure() && steps.build.outcome == 'failure' && env.BRPC_CCACHE_LIMIT != ''\n", stats)
        self.assertIn("continue-on-error: true", stats)
        self.assertIn("run: ccache --show-stats", stats)
        self.assertEqual(finish.strip(), "uses: ./.github/actions/finish-build-cache")

    def test_dependency_and_compiler_caches_have_independent_gates(self):
        fixed = self.action("setup-fixed-deps").split("\n    - ")
        restore, save = [step for step in fixed if "uses: actions/cache/" in step]
        for step in (restore, save):
            self.assertIn("key: ${{ steps.deps.outputs.key }}", step)
            self.assertIn("path: ${{ steps.deps.outputs.prefix }}", step)
        self.assertNotIn("if:", restore)
        self.assertIn("steps.restore.outputs.cache-hit != 'true' && github.repository == 'apache/brpc' "
                      "&& github.event_name == 'push' && github.ref == 'refs/heads/master'",
                      " ".join(save.split()))

        cache = self.action("setup-build-cache").split("\n    - ")
        restore = next(step for step in cache if "path: ~/.cache/ccache" in step)
        start = next(step for step in cache if "ccache_control.py start" in step)
        self.assertLess(cache.index(restore), cache.index(start))
        self.assertIn("if: inputs.kind == 'ccache' && steps.plan.outputs.persist == 'true'\n", restore)
        self.assertIn("if: inputs.kind == 'ccache'\n", start)

    def test_fixed_protobuf_requires_a_prefix(self):
        setup = self.action("compile-with-make").split("run: |")[1].split("sh config_brpc.sh")[0]
        result = subprocess.run(["bash", "-ec", setup], capture_output=True, text=True,
                                env=dict(os.environ, EXPECTED_PROTOBUF="3.5.1", BRPC_DEPS_PREFIX=""))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("BRPC_DEPS_PREFIX", result.stderr)

    def test_isolated_builds_after_a_failed_version(self):
        steps = self.action("compile-with-make-protobuf").split("\n  - ")
        clean = steps[1].split("run: |")[1]
        failed_stats = steps[-2].split("run: ")[1]
        setup = self.action("setup-build-cache").split("\n    - ")
        plan = setup[1].split("run: |")[1]
        configure = setup[3].split("run: |")[1].replace("${{ inputs.cmake-launcher }}", "false")
        _, show, measure, save = self.action("finish-build-cache").split("\n    - ")
        self.assertIn("steps.stats.outputs.save == 'true'", save)
        finish = "\n".join(step.split("run: ")[1] for step in (show, measure))
        compile_script = self.action("compile-with-make").split("run: |")[1]
        compile_script = compile_script.replace("${{ inputs.options }}", "--werror").replace("${{ env.proc_num }}", "2")
        with tempfile.TemporaryDirectory() as directory:
            home = Path(directory)
            work = home / "work"
            subprocess.run(["git", "init", "-q", work], check=True)
            (work / ".gitignore").write_text("config.mk\n")
            (work / "config_brpc.sh").write_text(
                'echo "PROTOC=$(command -v protoc)" > config.mk\n'
                'echo "PROTOBUF_HDR=$BRPC_DEPS_PREFIX/include/" >> config.mk\n'
                'echo "LIBS=$BRPC_DEPS_PREFIX/lib /usr/lib" >> config.mk\n')
            subprocess.run(["git", "add", "."], cwd=work, check=True)
            ccache = home / "ccache"
            ccache.write_text('#!/bin/sh\necho "$1" >> "$HOME/calls"\n'
                              'if [ "$1" = --print-stats ]; then echo "cache_miss 1"; fi\n')
            ccache.chmod(0o755)
            base_path = f"{home}:{os.environ['PATH']}"
            env = dict(os.environ, HOME=str(home), PATH=base_path, LD_LIBRARY_PATH="/base/lib",
                       GITHUB_WORKSPACE=str(work), RUNNER_TEMP=str(home), CC="gcc", CXX="g++",
                       GITHUB_ENV=str(home / "env"), GITHUB_PATH=str(home / "path"))
            for tag, version in self.versions:
                prefix = home / ".cache/brpc-ci/deps/protobuf/gcc" / tag
                (prefix / "bin").mkdir(parents=True)
                protoc = prefix / "bin/protoc"
                protoc.write_text(f'#!/bin/sh\necho "libprotoc {version}"\n')
                protoc.chmod(0o755)
                subprocess.run(["bash", "-ec", clean], cwd=work, env=env, check=True, capture_output=True)
                for path in (work / "config.mk", work / "build.o", home / ".cache/ccache", home / ".cache/ccache-bin"):
                    self.assertFalse(path.exists(), path)
                output = home / tag
                # Probe the plan's toolchain selection without invoking host compilers.
                probe = 'python3() { "$PROTOC" --version; echo "$LD_LIBRARY_PATH"; }\n'
                subprocess.run(["bash", "-ec", probe + plan], cwd=work, check=True,
                               env=dict(env, PROTOBUF_PREFIX=str(prefix), GITHUB_OUTPUT=str(output)))
                self.assertEqual(output.read_text().splitlines(), [f"libprotoc {version}", f"{prefix}/lib:/base/lib"])

                # Replay Configure ccache and apply the runner's environment updates between steps.
                key = f"gcc-make-protobuf-{tag}"
                restored = "previous" if tag == "21.12" else ""
                subprocess.run(["bash", "-ec", configure], cwd=self.github.parent, check=True,
                               env=dict(env, BRPC_CCACHE_LIMIT="256", SAVE_KEY=key, RESTORED_KEY=restored))
                env.update(line.split("=", 1) for line in (home / "env").read_text().splitlines())
                env["PATH"] = (home / "path").read_text().strip() + ":" + base_path
                (home / "env").unlink()
                (home / "path").unlink()
                self.assertEqual(env["CCACHE_DIR"], str(home / ".cache/ccache"))
                self.assertEqual(env["BRPC_CCACHE_LIMIT"], "256")
                self.assertEqual(env["BRPC_CCACHE_KEY"], key)
                self.assertEqual(env["BRPC_CCACHE_RESTORED"], restored)
                self.assertEqual(Path(shutil.which("gcc", path=env["PATH"])).resolve(), ccache.resolve())

                make = ('make() { echo "$PATH" > build.o; echo "$LD_LIBRARY_PATH" >> build.o; '
                        'mkdir -p "$CCACHE_DIR/a/b"; echo result > "$CCACHE_DIR/a/b/keyR"; '
                        '[[ "$1" == clean || "$EXPECTED_PROTOBUF" != 3.12.4 ]]; }\n')
                result = subprocess.run(["bash", "-ec", make + compile_script], cwd=work,
                                        env=dict(env, BRPC_DEPS_PREFIX=str(prefix), EXPECTED_PROTOBUF=version),
                                        capture_output=True, text=True)
                self.assertEqual(result.returncode, int(tag == "3.12.4"), result.stderr)
                self.assertEqual((work / "build.o").read_text().splitlines(),
                                 [f"{prefix}/bin:{env['PATH']}", f"{prefix}/lib:/base/lib"])
                self.assertFalse((home / "env").exists())
                self.assertFalse((home / "path").exists())

                output.write_text("")
                subprocess.run(["bash", "-ec", failed_stats if result.returncode else finish],
                               cwd=self.github.parent, check=True, capture_output=True,
                               env=dict(env, GITHUB_OUTPUT=str(output)))
                calls = ["--max-size=256Mi", "--zero-stats", "--show-stats"]
                if tag != "3.12.4":
                    calls += ["--print-stats", "--cleanup"]
                self.assertEqual((home / "calls").read_text().splitlines(), calls)
                (home / "calls").unlink()
                self.assertEqual(output.read_text(), {"3.5.1": "save=true\n", "3.12.4": "",
                                                      "21.12": "save=false\n"}[tag])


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
