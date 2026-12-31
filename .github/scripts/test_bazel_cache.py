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

import ast
from collections import Counter
from dataclasses import replace
from datetime import datetime, timedelta, timezone
import errno
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import textwrap
import unittest
from unittest import mock

import bazel_cache_policy as policy
import bazel_snapshot as snapshot
import ci_cache_gc as gc

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = ROOT / ".github/scripts"
VENDOR = "brpc-ci-v2-bz-v-Linux-X64-gcc-b7.2.1-pb27.3-" + "a" * 24 + "-"
SOURCE = "b" * 24


class TemporaryTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.base = Path(directory.name)


class SnapshotTest(TemporaryTest):
    def setUp(self):
        super().setUp()
        self.disk = self.base / "work/disk"
        self.cas = self.entry("cas", b"library")
        self.ac = self.entry("ac", b"action")

    def entry(self, kind, data):
        name = hashlib.sha256(data if kind == "cas" else b"action key").hexdigest()
        path = self.disk / kind / name[:2] / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def vendor(self):
        key = snapshot.pack(self.base, "vendor", VENDOR)
        identity = snapshot.restore(self.base, "vendor", key, VENDOR)
        return key, f"brpc-ci-v2-bz-c-Linux-X64-gcc-b7.2.1-pb27.3-{identity}-gcc-ut-"

    def test_inventory_and_cas_integrity(self):
        for name in ("ac/tmp", "cas/ff/" + "0" * 64, "other/00/" + "0" * 64, "ac/00/1234"):
            path = self.disk / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        inventory = snapshot.inventory(self.disk)
        self.assertEqual(inventory, {
            str(self.cas.relative_to(self.disk)): self.cas.name,
            str(self.ac.relative_to(self.disk)): hashlib.sha256(b"action").hexdigest(),
        })
        self.cas.write_bytes(b"bad")
        with self.assertRaisesRegex(ValueError, "CAS"):
            snapshot.inventory(self.disk)

    def test_delta_ignores_mtime_and_rejects_changed_parent(self):
        before = snapshot.inventory(self.disk)
        os.utime(self.ac, (1, 1))
        os.utime(self.cas, (2, 2))
        self.assertEqual(snapshot.delta(before, snapshot.inventory(self.disk)), {})
        self.ac.write_bytes(b"mutant")
        os.utime(self.ac, (1, 1))
        with self.assertRaisesRegex(ValueError, "changed"):
            snapshot.delta(before, snapshot.inventory(self.disk))
        self.ac.unlink()
        with self.assertRaisesRegex(ValueError, "disappeared"):
            snapshot.delta(before, snapshot.inventory(self.disk))

    def test_consume_parent_and_delta_by_rename(self):
        inode = self.cas.stat().st_ino
        with mock.patch.object(os, "rename", wraps=os.rename) as rename:
            _, prefix = self.vendor()
            self.assertEqual(rename.call_count, 4)
        self.assertEqual(self.cas.stat().st_ino, inode)
        extra = self.entry("cas", b"brpc")
        key = snapshot.pack(self.base, "core", prefix, SOURCE)
        self.assertEqual(key, prefix + SOURCE)
        self.assertFalse(extra.exists())
        self.assertEqual(len(snapshot.inventory(self.base / "core/disk")), 1)
        self.assertEqual(snapshot.restore(self.base, "core", key, prefix), SOURCE)
        self.assertEqual(snapshot.inventory(self.base / "core/disk"), {})
        self.assertEqual(extra.read_bytes(), b"brpc")
        self.assertEqual(self.cas.read_bytes(), b"library")

    def test_key_manifest_and_parent_binding(self):
        vendor, prefix = self.vendor()
        extra = self.entry("cas", b"brpc")
        with self.assertRaisesRegex(ValueError, "prefix"):
            snapshot.pack(self.base, "core", prefix.replace("gcc-", "clang-"), SOURCE)
        key = snapshot.pack(self.base, "core", prefix, SOURCE)
        manifest = self.base / "core/manifest"
        contents = json.loads(manifest.read_text())
        self.assertEqual(contents["vendor"], vendor)
        contents["vendor"] = vendor + "-old"
        manifest.write_text(json.dumps(contents))
        with self.assertRaisesRegex(ValueError, "another vendor"):
            snapshot.restore(self.base, "core", key, prefix)
        self.assertFalse(extra.exists())

    def test_cross_device_failure_leaves_no_partial_layer(self):
        key = snapshot.pack(self.base, "vendor", VENDOR)
        moves = [mock.DEFAULT, OSError(errno.EXDEV, "cross-device rename")]
        with mock.patch.object(os, "rename", wraps=os.rename, side_effect=moves) as rename:
            with self.assertRaises(OSError) as error:
                snapshot.restore(self.base, "vendor", key, VENDOR)
        self.assertEqual(error.exception.errno, errno.EXDEV)
        self.assertEqual(rename.call_count, 2)
        self.assertEqual(snapshot.inventory(self.disk), {})

    def test_reject_unexpected_matched_key_and_modified_ac(self):
        key = snapshot.pack(self.base, "vendor", VENDOR)
        with self.assertRaisesRegex(ValueError, "key"):
            snapshot.restore(self.base, "vendor", VENDOR + SOURCE, VENDOR)
        (self.base / "vendor/disk" / self.ac.relative_to(self.disk)).write_bytes(b"bad")
        with self.assertRaisesRegex(ValueError, "inventory"):
            snapshot.restore(self.base, "vendor", key, VENDOR)
        self.assertFalse(self.cas.exists())

    def test_space_degrades_one_layer_at_a_time(self):
        with mock.patch.object(shutil, "disk_usage") as usage:
            for layer, gib in (("vendor", 9), ("core", 8), ("external", 6)):
                usage.return_value.free = gib * 1024**3
                self.assertTrue(snapshot.available(self.base, layer))
                usage.return_value.free -= 1
                self.assertFalse(snapshot.available(self.base, layer))

    def test_bep_summary(self):
        path = self.base / "test.bep"
        metrics = {"actionSummary": {"runnerCount": [
            {"name": "disk cache hit", "count": 9, "execKind": "Remote"},
            {"name": "processwrapper-sandbox", "count": 3, "execKind": "Local"},
            {"name": "total", "count": 14}]}, "timingMetrics": {"wallTimeInMs": "700"}}
        path.write_text('{}\n' + json.dumps({"buildMetrics": metrics}))
        result = snapshot.bep_summary(path)
        for text in ("9 disk cache hits", "3 local", "14 total", "700 ms"):
            self.assertIn(text, result)
        path.write_text('{"buildMetrics": {"timingMetrics": {}}}')
        self.assertEqual(snapshot.bep_summary(path), "`test` has no build metrics")


def module_calls(module, name):
    for stmt in ast.parse(module.read_text()).body:
        if not isinstance(stmt, ast.Expr) or not isinstance(stmt.value, ast.Call):
            continue
        call = stmt.value
        if isinstance(call.func, ast.Name) and call.func.id == name:
            yield {kw.arg: ast.literal_eval(kw.value) for kw in call.keywords}


class PolicyTest(TemporaryTest):
    def test_root_and_example_share_direct_rules_cc(self):
        for root in (ROOT, ROOT / policy.EXAMPLE):
            module = root / "MODULE.bazel"
            versions = []
            for dep in module_calls(module, "bazel_dep"):
                if dep["name"] == "rules_cc":
                    self.assertFalse(dep.get("dev_dependency"), module)
                    versions.append(dep["version"])
            self.assertEqual(versions, ["0.2.16"], module)

    def test_root_and_example_share_non_bcr_registries(self):
        secretflow = "https://raw.githubusercontent.com/secretflow/bazel-registry/main"
        babylon = "https://baidu.github.io/babylon/registry"
        expected = [
            dict(module_name="leveldb", registry=secretflow),
            dict(module_name="openssl", version="3.3.2.bcr.1", registry=secretflow),
            dict(module_name="libunwind", registry="https://raw.githubusercontent.com/apache/brpc/master/registry"),
            dict(module_name="thrift", registry=babylon),
            dict(module_name="libevent", registry=babylon),
        ]
        for root in (ROOT, ROOT / policy.EXAMPLE):
            self.assertCountEqual(list(module_calls(root / "MODULE.bazel", "single_version_override")),
                                  expected, root)

    def test_lockfiles_require_exact_restore(self):
        action = (ROOT / ".github/actions/setup-build-cache/action.yml").read_text()
        self.assertIn("inputs.layer != 'downloads' && steps.keys.outputs.repo-prefix || ''", action)
        restore = action.split("restore-locks")[0].rsplit("- name: ", 1)[1]
        self.assertIn("if: inputs.kind == 'bazel' && steps.bazel-repo-cache.outputs.cache-hit == 'true'", restore)
        self.assertNotIn("common --disk_cache", action)
        old = Path.cwd()
        self.addCleanup(os.chdir, old)
        os.chdir(self.base)
        policy.EXAMPLE.mkdir(parents=True)
        with mock.patch.dict(os.environ, HOME=str(self.base), BRPC_BAZEL_PROFILE="gcc-ut"):
            files = (Path("MODULE.bazel.lock"), policy.EXAMPLE / "MODULE.bazel.lock")
            for path in files:
                path.write_text(str(path))
            policy.locks(save=True)
            for path in files:
                path.unlink()
            policy.locks(save=False)
            for path in files:
                self.assertEqual(path.read_text(), str(path))
            files[1].unlink()
            for profile in ("new-pb", "macos"):
                with self.subTest(profile=profile), mock.patch.dict(os.environ, BRPC_BAZEL_PROFILE=profile):
                    files[0].write_text(profile)
                    policy.locks(save=True)
                    files[0].unlink()
                    policy.locks(save=False)
                    self.assertEqual(files[0].read_text(), profile)
                    self.assertFalse(files[1].exists())
            files[0].unlink()
            for profile in ("gcc-ut", "new-pb", "macos"):
                with self.subTest(profile=profile), mock.patch.dict(os.environ, BRPC_BAZEL_PROFILE=profile):
                    with self.assertRaises(FileNotFoundError) as error:
                        policy.locks(save=True)
                    self.assertEqual(Path(error.exception.filename), files[0])
                    self.assertFalse(files[0].exists())

    def test_dependencies_and_effective_versions(self):
        module = self.base / "MODULE.bazel"
        module.write_text("bazel_dep(name = 'protobuf', version = '27.3')")
        initial = policy.deps_hash(self.base, "7.2.1", "27.3")
        self.assertNotEqual(policy.deps_hash(self.base, "8.3.1", "27.3"), initial)
        new = policy.deps_hash(self.base, "8.3.1", "35.1", override_pb=True)
        self.assertNotEqual(new, policy.deps_hash(self.base, "8.3.1", "27.3"))
        module.write_text(policy.override(module.read_text(), "35.1"))
        self.assertIn("version = '35.1'", module.read_text())
        self.assertEqual(new, policy.deps_hash(self.base, "8.3.1", "35.1"))
        with self.assertRaises(ValueError):
            policy.override("# no protobuf entry", "35.1")
        for name in (".bazelversion", ".bazelrc", "WORKSPACE", "WORKSPACE.bzlmod",
                     "registry/x/y", "bazel/third_party/z/file",
                     *(policy.EXAMPLE / n for n in (".bazelrc", ".bazelversion", "MODULE.bazel"))):
            path = self.base / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
            self.assertNotEqual(new, policy.deps_hash(self.base, "8.3.1", "35.1"), name)
            path.unlink()
        (self.base / "MODULE.bazel.lock").touch()
        self.assertEqual(new, policy.deps_hash(self.base, "8.3.1", "35.1"))

    def test_multiline_protobuf_and_unmodified_module_bytes(self):
        text = """bazel_dep(name = "other", version = "1")
bazel_dep(
    name = "protobuf",
    repo_name = "com_google_protobuf",
    version = "27.3",
)
"""
        self.assertEqual(policy.override(text, "35.1"), text.replace("27.3", "35.1"))
        module = self.base / "MODULE.bazel"
        module.write_text(text)
        with mock.patch.object(policy, "override", side_effect=AssertionError):
            original = policy.deps_hash(self.base, "7.2.1", "27.3")
            module.write_bytes(text.replace("\n", "\r\n").encode())
            self.assertNotEqual(original, policy.deps_hash(self.base, "7.2.1", "27.3"))

    def test_protobuf_ignores_commented_versions(self):
        text = """# bazel_dep(name="protobuf", version="27.1")
bazel_dep(
    name="protobuf",  # version = "27.2"
    version="27.3",
)
"""
        self.assertEqual([node.value for node in policy.protobuf_versions(text)], ["27.3"])
        self.assertEqual(policy.override(text, "35.1"), text.replace("27.3", "35.1"))
        reordered = 'note = "中文"; bazel_dep(version="27.3", name="protobuf")'
        self.assertEqual(policy.override(reordered, "35.1"), reordered.replace("27.3", "35.1"))
        with self.assertRaises(ValueError):
            policy.override(text + reordered, "35.1")

    def test_download_groups_and_compiler_domains(self):
        keys = {k.profile: k for k in policy.planned_keys()}
        self.assertEqual(len({k.repo for k in keys.values()}), 3)
        self.assertEqual(len({k.bazelisk for k in keys.values()}), 3)
        self.assertEqual(len({k.vendor_prefix for k in keys.values()}), 4)
        self.assertEqual(keys["gcc-ut"].vendor_prefix, keys["rdma"].vendor_prefix)
        self.assertEqual(keys["clang-ut"].vendor_prefix, keys["clang-all"].vendor_prefix)
        script = (ROOT / ".github/scripts/bazel_ci.sh").read_bytes()
        for profile, k in keys.items():
            base_recipe = policy.digest(k.deps.encode() + script)
            if profile in ("clang-ut", "clang-all", "new-pb"):
                self.assertNotEqual(k.recipe, base_recipe, profile)
            else:
                self.assertEqual(k.recipe, base_recipe, profile)
        self.assertIn("-b8.3.1-pb35.1-", keys["new-pb"].repo)

    def test_setup_matches_planner_and_pins_toolchain(self):
        output, env = self.base / "out", self.base / "env"
        with mock.patch.dict(os.environ, HOME=str(self.base), RUNNER_OS="Linux", RUNNER_ARCH="X64",
                             GITHUB_OUTPUT=str(output), GITHUB_ENV=str(env),
                             TEST_PROTOBUF_VERSION="35.1", USE_BAZEL_VERSION="8.3.1"), \
                mock.patch.object(shutil, "which", return_value="/usr/local/bin/bazel"):
            policy.configure("new-pb")
        expected = next(k for k in policy.planned_keys() if k.profile == "new-pb")
        outputs = dict(s.split("=", 1) for s in output.read_text().splitlines())
        self.assertEqual(outputs["repo-key"], expected.repo)
        self.assertEqual(outputs["vendor-prefix"], expected.vendor_prefix)
        self.assertEqual(outputs["source-id"], expected.source)
        settings = dict(s.split("=", 1) for s in env.read_text().splitlines())
        self.assertEqual(settings["USE_BAZEL_VERSION"], "8.3.1")
        self.assertEqual((settings["CC"], settings["CXX"]), ("clang", "clang++"))
        for platform in ("LINUX", "DARWIN"):
            self.assertEqual(settings["BAZELISK_HOME_" + platform], settings["BAZELISK_HOME"])

    def test_normal_setup_preserves_directory_version_selection(self):
        env = self.base / "env"
        with mock.patch.dict(os.environ, RUNNER_OS="Linux", RUNNER_ARCH="X64",
                             GITHUB_OUTPUT=str(self.base / "out"), GITHUB_ENV=str(env),
                             TEST_PROTOBUF_VERSION="", USE_BAZEL_VERSION=""), \
                mock.patch.object(shutil, "which", return_value="/usr/local/bin/bazel"), \
                mock.patch.object(policy, "override", side_effect=AssertionError):
            policy.configure("gcc-ut")
        self.assertNotIn("USE_BAZEL_VERSION=", env.read_text())


class PlannerTest(TemporaryTest):
    now = datetime(2026, 1, 12, tzinfo=timezone.utc)
    next_cache_id = 1

    @classmethod
    def setUpClass(cls):
        cls.profiles = list(policy.planned_keys())
        cls.gcc = cls.profiles[0]

    def cache(self, key, size=10, age=0, ref=gc.MASTER, cache_id=None):
        if cache_id is None:
            cache_id = self.next_cache_id
            self.next_cache_id += 1
        timestamp = (self.now - timedelta(days=age)).isoformat()
        return dict(id=cache_id, key=key, size_in_bytes=size * policy.MB, ref=ref,
                    created_at=timestamp, last_accessed_at=timestamp)

    def ccache(self, sha, tcid="a", recipe="b", **kwargs):
        key = f"brpc-ci-v2-cc-linux-x64-clang-unittest-{tcid * 16}-{recipe * 16}-{sha * 40}"
        return self.cache(key, **kwargs)

    def test_gc_allowlist_ttl_and_strict(self):
        keys = ["Linux-bazel-disk-old", "macOS-bazel-disk-old", "brpc-ci-v2-bz-v-old",
                "brpc-ci-v2-bz-c-old", "brpc-ci-v2-cc-x", "brpc-ci-v2-dep-x",
                "Linux-bazel-repository-x", "macOS-bazel-repository-x", "Linux-ccache-x",
                "macOS-ccache-x", "brpc-ci-v2-repo-old", "brpc-ci-v2-bazelisk-old",
                "x-Linux-bazel-disk-old", "brpc-ci-v2-depends-x"]
        entries = [self.cache(key, age=7, cache_id=i) for i, key in enumerate(keys)]
        entries.append(self.cache("Linux-bazel-disk-new", cache_id=99))
        self.assertEqual(gc.inventory(entries)["other"], 20 * policy.MB)
        kept, deleted, dry = gc.collect(entries, self.now, False)
        self.assertCountEqual(deleted, range(5))
        self.assertCountEqual(dry, range(5, 12))
        self.assertEqual(len(kept), 10)
        kept, deleted, dry = gc.collect(entries, self.now, True)
        self.assertCountEqual(deleted, [0, 1, 2, 3, 4, 6, 7, 10, 11])
        self.assertCountEqual(dry, [5, 8, 9])
        self.assertCountEqual([e["id"] for e in kept], [5, 8, 9, 12, 13, 99])

    def test_superseded_ccache_is_deleted_immediately_by_creation_time(self):
        previous = self.ccache("b", cache_id=2)
        previous["created_at"] = (self.now - timedelta(seconds=1)).isoformat()
        entries = [previous, self.ccache("a", cache_id=3),
                   self.ccache("c", age=1 / 24, cache_id=1),
                   self.ccache("b", age=2, ref="refs/pull/1/merge", cache_id=4)]
        for strict in (False, True):
            kept, deleted, dry = gc.collect(entries, self.now, strict)
            self.assertCountEqual([e["id"] for e in kept], [3, 4])
            self.assertCountEqual(deleted, [1, 2])
            self.assertEqual(dry, [])

    def test_superseded_ccache_respects_gc_allowlist(self):
        entries = [self.ccache("c", cache_id=3), self.ccache("b", age=1 / 24, cache_id=2),
                   self.ccache("a", age=7, cache_id=1)]
        with mock.patch.object(gc, "DEFAULT_GC", gc.DEFAULT_GC - {"ccache"}):
            self.assertEqual(gc.collect(entries, self.now, False), (entries, [], [2, 1]))

    def test_ccache_creation_time_ties_and_duplicate_ids(self):
        older = self.ccache("b", size=1000)
        latest = self.ccache("a", size=800)
        other = self.cache("unrelated", 6000)
        for entries in ([older, latest], [latest, older], [latest, older, latest.copy()]):
            self.assertEqual(gc.collect(entries, self.now, False), ([latest], [older["id"]], []))
            self.assertEqual(gc.inventory(entries)["ccache"], 1800 * policy.MB)
            # Only one copy of the higher ID's 800 MB leaves room for a 700 MB job.
            self.assertTrue(gc.plan(entries + [other], [self.gcc]))

    def test_expired_ccache_does_not_reactivate_a_recently_accessed_generation(self):
        older = self.ccache("a", age=8, cache_id=1)
        older["last_accessed_at"] = self.now.isoformat()
        latest = self.ccache("b", age=7, cache_id=2)
        self.assertEqual(gc.collect([older, latest], self.now, False), ([], [2, 1], []))

    def test_ccache_slots_expire_only_after_seven_idle_days_under_pressure(self):
        old_recipe = self.ccache("c", recipe="d", age=10, cache_id=3)
        old_recipe["last_accessed_at"] = (self.now - timedelta(days=3)).isoformat()
        entries = [self.ccache("a", age=1, cache_id=1),
                   self.ccache("b", tcid="c", age=7, cache_id=2), old_recipe,
                   self.cache("unrelated", policy.RESIDENT_MB, age=2, cache_id=4)]
        before = self.now - timedelta(seconds=1)
        for strict in (False, True):
            self.assertEqual(gc.collect(entries, before, strict)[1:], ([], []))
            kept, deleted, dry = gc.collect(entries, self.now, strict)
            self.assertEqual((deleted, dry), ([2], []))
            self.assertCountEqual([e["id"] for e in kept], [1, 3, 4])

    def test_only_newest_ccache_counts_toward_resident_budget(self):
        k = self.gcc
        previous = self.ccache("b", size=800, age=1)
        entries = [self.cache(k.bazelisk), self.cache(k.repo), self.cache(k.vendor_prefix + SOURCE),
                   self.cache("unrelated", 6120), self.ccache("a", size=1000),
                   previous, self.ccache("c", size=700, age=2)]
        # The 350 MB core fills the resident budget. Both older generations fill rotation.
        self.assertEqual([row["layer"] for row in gc.plan(entries, [k])], ["core"])
        self.assertEqual(gc.plan(entries + [self.cache("more", 1)], [k]), [])
        previous["size_in_bytes"] += policy.MB
        self.assertEqual(gc.plan(entries, [k]), [])

    def test_maintenance_after_master_push_including_partial_failure(self):
        workflow = (ROOT / ".github/workflows/ci-cache-maintenance.yml").read_text()
        triggers, jobs = workflow.split("\njobs:\n")
        triggers, concurrency = triggers.split("\nconcurrency:\n")
        self.assertIn("  workflow_run:\n"
                      "    workflows:\n"
                      "      - Build and Test on Linux\n"
                      "      - Build on Macos\n"
                      "    branches: [master]\n"
                      "    types: [completed]\n", triggers)
        plan = jobs.split("  plan:\n")[1].split("    runs-on:")[0]
        gate = ("github.repository == 'apache/brpc' && github.ref == 'refs/heads/master' && "
                "(github.event_name != 'workflow_run' || "
                "(github.event.workflow_run.event == 'push' && "
                "github.event.workflow_run.conclusion != 'cancelled' && "
                "github.event.workflow_run.conclusion != 'skipped'))")
        self.assertEqual(" ".join(plan.split()), "if: >- " + gate)
        self.assertEqual(" ".join(concurrency.split()),
                         "group: >- ${{ " + gate + " && 'ci-cache-maintenance' || "
                         "format('ci-cache-maintenance-skip-{0}', github.run_id) }} "
                         "cancel-in-progress: false")

    def test_api_deletes_only_by_exact_id(self):
        entries = [self.cache("Linux-bazel-disk-x", 1000, age=8, cache_id=88),
                   self.cache("macOS-bazel-disk-y", 1000, age=9, cache_id=89),
                   self.ccache("a", size=1000, age=10, cache_id=37),
                   self.cache("brpc-ci-v2-dep-x", 6000, age=8, cache_id=38)]
        missing = subprocess.CalledProcessError(1, "gh", output="HTTP/1.1 404 Not Found\r\n\r\n")
        removed = subprocess.CompletedProcess("gh", 0, stdout="HTTP/2 204\n")
        with mock.patch.dict(os.environ, GITHUB_REPOSITORY="apache/brpc", GITHUB_SHA="a" * 40,
                             GITHUB_RUN_NUMBER="0", STRICT_GC="false",
                             GITHUB_OUTPUT=str(self.base / "out"),
                             GITHUB_STEP_SUMMARY=str(self.base / "report")), \
                mock.patch.object(gc, "planned_keys", return_value=[self.gcc]), \
                mock.patch.object(subprocess, "check_output",
                                  side_effect=["a" * 40 + "\n", "\n".join(map(json.dumps, entries))]) as api, \
                mock.patch.object(subprocess, "run", side_effect=[missing, removed, removed]) as delete:
            gc.main()
        self.assertIn("--paginate", api.call_args_list[1].args[0])
        self.assertEqual(delete.call_args_list, [
            mock.call(["gh", "api", "--include", "--silent", "--method", "DELETE",
                       f"repos/apache/brpc/actions/caches/{cache_id}"],
                      stdout=subprocess.PIPE, text=True, check=True) for cache_id in (88, 89, 37)])
        out = dict(line.split("=", 1) for line in (self.base / "out").read_text().splitlines())
        self.assertEqual(out["warmup"], "true")
        matrix = json.loads(out["matrix"])["include"]
        self.assertEqual([row["layer"] for row in matrix], ["downloads"])
        self.assertIn("Removed 2, not found (404) 1, dry-run 1", out["summary"])
        report = (self.base / "report").read_text()
        self.assertIn(out["summary"], report)
        self.assertIn("Removed IDs [89, 37]", report)
        self.assertIn("Dry-run IDs [38]", report)
        self.assertIn("Not found (404) IDs [88]", report)

    def test_delete_propagates_other_failures(self):
        for code, output in [(1, "HTTP/2 401"), (1, "HTTP/2 429"),
                             (1, "HTTP/2 403 Forbidden\nX-Request-ID: 404"),
                             (1, "HTTP/1.1 500 Internal Server Error\nHTTP/2 404"),
                             (1, ""), (1, None), (2, "HTTP/2 404")]:
            error = subprocess.CalledProcessError(code, "gh", output=output, stderr="network 404")
            with self.subTest(code=code, output=output), \
                    mock.patch.object(subprocess, "run", side_effect=error):
                with self.assertRaises(subprocess.CalledProcessError) as raised:
                    gc.delete_cache("caches", 404)
                self.assertIs(raised.exception, error)

    def test_stale_master_rerun_skips_gc_and_warmup(self):
        with mock.patch.dict(os.environ, GITHUB_REPOSITORY="apache/brpc", GITHUB_SHA="a" * 40,
                             STRICT_GC="true", GITHUB_OUTPUT=str(self.base / "out"),
                             GITHUB_STEP_SUMMARY=str(self.base / "report")), \
                mock.patch.object(subprocess, "check_output", return_value="b" * 40 + "\n") as api, \
                mock.patch.object(subprocess, "run") as delete:
            gc.main()
        api.assert_called_once()
        delete.assert_not_called()
        out = (self.base / "out").read_text()
        self.assertIn("warmup=false", out)
        self.assertIn('matrix={"include": []}', out)
        self.assertIn("Skipped stale master checkout", (self.base / "report").read_text())

    def test_pressure_never_targets_current_pr1_or_unknown_caches(self):
        entries = [self.cache("brpc-ci-v2-dep-new", 4000, age=2, cache_id=1),
                   self.cache("unmanaged", 3500, age=8, cache_id=2),
                   self.cache("macOS-ccache-old", 400, age=0.5, cache_id=3),
                   self.cache("Linux-bazel-repository-old", 400, age=0.4, cache_id=4)]
        self.assertEqual(gc.collect(entries, self.now, False)[1:], ([], [3, 4]))
        self.assertEqual(gc.collect(entries, self.now, True)[1:], ([4], [3]))

    def test_rollback_keeps_master_parent_and_downloads(self):
        k = self.gcc
        parent = k.vendor_prefix + SOURCE
        # Recipe B is newer, but master has returned to A. Exercise both
        # expiration and early retirement under quota pressure.
        for age in (8, 0.5):
            entries = [self.cache(parent, age=age, cache_id=1),
                       self.cache(k.repo, age=age, cache_id=2),
                       self.cache(k.bazelisk, age=age, cache_id=3),
                       self.cache(parent.replace(k.recipe, "e" * 24), cache_id=4),
                       self.cache(k.repo_prefix + "f" * 64, cache_id=5),
                       self.cache("unrelated", size=7500, cache_id=6),
                       self.cache(parent, age=9, ref="refs/pull/1/merge", cache_id=7)]
            for strict in (False, True):
                kept, deleted, dry = gc.collect(entries, self.now, strict, [k])
                self.assertEqual((deleted, dry), ([7], []))
                self.assertEqual(gc.matched_vendor(gc.master_caches(kept), k.vendor_prefix), parent)

    def recipe_generations(self):
        digest = hashlib.sha256(b"library").hexdigest()
        entry = self.base / "work/disk/cas" / digest[:2] / digest
        entry.parent.mkdir(parents=True)
        entry.write_bytes(b"library")
        for k in (self.gcc, replace(self.gcc, recipe="f" * 24)):
            key = snapshot.pack(self.base, "vendor", k.vendor_prefix)
            yield k, snapshot.restore(self.base, "vendor", key, k.vendor_prefix)

    def test_recipe_change_rebuilds_core_for_identical_vendor_files(self):
        (r1, v1), (r2, v2) = self.recipe_generations()
        self.assertNotEqual(v1, v2)
        self.assertNotEqual(r1.core_prefix(v1), r2.core_prefix(v2))
        core1 = r1.core_prefix(v1) + r1.source
        core2 = r2.core_prefix(v2) + r2.source
        self.assertEqual(gc.slot(core1), gc.slot(core2))
        entries = [self.cache(r1.bazelisk), self.cache(r1.repo),
                   self.cache(r1.vendor_prefix + v1), self.cache(core1),
                   self.cache(r2.vendor_prefix + v2)]
        self.assertEqual([row["layer"] for row in gc.plan(entries, [r2])], ["core"])
        self.assertEqual(gc.plan(entries + [self.cache(core2)], [r2]), [])

    def test_rollback_keeps_exact_core_then_latest_matching_fallback(self):
        (k, v1), (r2, v2) = self.recipe_generations()
        prefix = k.core_prefix(v1)
        entries = [
            self.cache(k.vendor_prefix + v1, age=10, cache_id=1),
            self.cache(prefix + k.source, age=9, cache_id=2),
            self.cache(prefix + "d" * 24, age=8, cache_id=3),
            self.cache(prefix + "e" * 24, age=7, cache_id=4),
            self.cache(r2.vendor_prefix + v2, age=2, cache_id=5),
            self.cache(r2.core_prefix(v2) + r2.source, age=2, cache_id=6),
        ]
        for expected in (2, 4):
            kept, deleted, _ = gc.collect(entries, self.now, False, [k])
            self.assertCountEqual([e["id"] for e in kept], [1, expected])
            self.assertTrue({5, 6}.issubset(deleted))
            entries = [e for e in entries if e["id"] != expected]

    def test_rollback_quota_uses_the_restored_generation(self):
        (k, v1), (r2, v2) = self.recipe_generations()
        rdma = next(p for p in self.profiles if p.profile == "rdma")
        # Either add RDMA alongside the exact core, or replace a 50 MB
        # fallback. Both reservations land at 7500 MB resident, 1500 MB rotating.
        for source, profiles, target, replaced in (
                (k.source, [k, rdma], "rdma", 0), ("d" * 24, [k], "gcc-ut", 50)):
            entries = [
                self.cache(k.bazelisk), self.cache(k.repo, age=8),
                self.cache(k.vendor_prefix + v1, 100, age=8),
                self.cache(k.core_prefix(v1) + source, 50, age=8),
                self.cache(k.repo_prefix + "f" * 64, 550 - replaced),
                self.cache(r2.vendor_prefix + v2, 650),
                self.cache(r2.core_prefix(v2) + r2.source, 300),
                self.cache("unrelated", 6980 + replaced),
            ]
            self.assertEqual([row["profile"] for row in gc.plan(entries, profiles)], [target])
            self.assertEqual(gc.plan(entries + [self.cache("more", 1)], profiles), [])
            entries[-2]["size_in_bytes"] += policy.MB
            self.assertEqual(gc.plan(entries, profiles), [])

    def test_failed_publication_does_not_starve_other_candidates(self):
        # Keep the inventory fixed as if every attempted publish failed.
        k = self.gcc
        entries = [self.cache(k.repo), self.cache(k.bazelisk), self.cache(k.vendor_prefix + SOURCE)]
        expected = {("downloads", p) for p in ("new-pb", "macos")}
        expected.update(("vendor", p) for p in ("clang-ut", "new-pb", "macos"))
        expected.update(("core", p) for p in ("gcc-ut", "gcc-all", "rdma", "flatbuffers"))
        first = []
        for run in range(len(expected)):
            with mock.patch.dict(os.environ, GITHUB_RUN_NUMBER=str(run)):
                batch = gc.plan(entries, self.profiles)
                self.assertEqual(batch, gc.plan(entries, self.profiles))
            self.assertLessEqual(sum(row["budget"] for row in batch), 700)
            first.append((batch[0]["layer"], batch[0]["profile"]))
        self.assertCountEqual(first, expected)

    def test_bounded_rollout_and_no_duplicate_producers(self):
        entries = []
        layers = Counter()
        for _ in range(16):
            batch = gc.plan(entries, self.profiles)
            if not batch:
                break
            self.assertLessEqual(sum(row["budget"] for row in batch), 700)
            for row in batch:
                layer = row["layer"]
                layers[layer] += 1
                k = next(k for k in self.profiles if k.profile == row["profile"])
                if layer == "downloads":
                    entries.extend([self.cache(k.bazelisk), self.cache(k.repo)])
                elif layer == "vendor":
                    entries.append(self.cache(k.vendor_prefix + SOURCE))
                else:
                    self.assertIn(k.vendor_prefix + SOURCE, [e["key"] for e in entries])
                    entries.append(self.cache(k.core_prefix(SOURCE) + k.source))
        self.assertEqual(layers, {"downloads": 3, "vendor": 4, "core": 8})
        self.assertEqual(gc.plan(entries, self.profiles), [])

    def test_quota_accounts_for_other_refs_and_rotation(self):
        k = self.gcc
        downloads = [self.cache(k.bazelisk), self.cache(k.repo)]
        entries = downloads + [self.cache("external", 6800, ref="refs/pull/1/merge")]
        self.assertEqual(gc.plan(entries, [k]), [])
        old = k.vendor_prefix.replace(k.recipe, "e" * 24) + SOURCE
        entries.append(self.cache(old, 700))
        self.assertEqual(gc.plan(entries, [k]), [])
        entries[2] = self.cache("external", 6700)
        self.assertEqual(gc.plan(entries, [k])[0]["layer"], "vendor")
        entries.append(self.cache(old[:-1] + "c", 1000, age=2))
        self.assertEqual(gc.plan(entries, [k]), [])
        kept, deleted, _ = gc.collect(entries, self.now, False)
        self.assertEqual(len(deleted), 1)
        self.assertEqual(gc.plan(kept, [k])[0]["layer"], "vendor")


class ConsumerTest(TemporaryTest):
    def setUp(self):
        super().setUp()
        self.disk = self.base / "work/disk"
        self.disk.mkdir(parents=True)
        self.env = dict(os.environ, PATH=f"{self.base}:{os.environ['PATH']}", RUNNER_TEMP=str(self.base),
                        HOME=str(self.base), PYTHONPATH=str(self.base),
                        BRPC_BAZEL_DISK_CACHE=str(self.disk), GITHUB_STEP_SUMMARY=str(self.base / "report"))
        # Run the real snapshot CLI with deterministic free space in the subprocess.
        (self.base / "sitecustomize.py").write_text(
            "import os, shutil\n"
            "from types import SimpleNamespace\n"
            "shutil.disk_usage = lambda path: SimpleNamespace(free=int(os.getenv('FREE_GIB', '6')) * 1024**3)\n")
        for name, script in {
            "sleep": 'echo "sleep $1" >> "$RUNNER_TEMP/log"',
            "bazel": """
echo "$@" >> "$RUNNER_TEMP/log"
pwd >> "$RUNNER_TEMP/cwd"
if [[ -d $BRPC_BAZEL_DISK_CACHE ]]; then echo "$@" >> "$RUNNER_TEMP/with-disk"; fi
cmd=$1
if [[ $1 == --batch ]]; then cmd=$3; fi
if [[ $cmd == "$RETRY" && $(grep -Fxc -- "$*" "$RUNNER_TEMP/log") -lt 4 ]]; then
    exit 1
fi
if [[ $cmd == "$FAIL" ]]; then exit 42; fi
if [[ $1 == test && -d $BRPC_BAZEL_DISK_CACHE ]]; then exit 43; fi
for arg; do
    if [[ $arg == --build_event_json_file=* ]]; then
        echo '{"buildMetrics":{"actionSummary":{"runnerCount":[{"name":"disk cache hit","count":7}]}}}' > "${arg#*=}"
        if [[ $CORRUPT_BEP == true ]]; then echo '{' > "${arg#*=}"; fi
    fi
done
if [[ $cmd == build && $2 != --nobuild && $* == *" $FAIL_TARGET" ]]; then exit 42; fi
""",
        }.items():
            path = self.base / name
            path.write_text("#!/usr/bin/env bash\n" + script)
            path.chmod(0o755)

    def build(self, profile, *args, **env):
        result = subprocess.run(
            [SCRIPTS / "bazel_ci.sh", *args], cwd=ROOT, capture_output=True, text=True,
            env=dict(self.env, BRPC_BAZEL_PROFILE=profile, **env))
        self.stdout = result.stdout
        return result.returncode, (self.base / "log").read_text().splitlines()

    def test_working_disk_selection(self):
        action = (ROOT / ".github/actions/setup-build-cache/action.yml").read_text()
        condition = action.split("USE_DISK: >-", 1)[1].split("${{", 1)[1].split("}}", 1)[0]
        # These string comparisons and boolean operators also work in Bash [[ ... ]].
        fields = ("inputs.cache-mode", "inputs.profile", "inputs.layer", "steps.parent.outputs.id",
                  "steps.vendor-space.outputs.available", "steps.core-space.outputs.available")
        for i, field in enumerate(fields, 1):
            condition = condition.replace(field, f'"${i}"')
        script = "[[ " + " ".join(condition.split()) + " ]]"

        def check(expected, profile, mode="read", layer="", parent="", vendor="true", core="false"):
            args = [mode, profile, layer, parent, vendor, core]
            with self.subTest(args=args):
                result = subprocess.run(["bash", "-c", script, "USE_DISK", *args])
                self.assertEqual(result.returncode, 0 if expected else 1)

        for profile in policy.PROFILES:
            check(profile in ("gcc-all", "clang-all"), profile)
            check(False, profile, vendor="false")
            check(True, profile, parent="restored")
            check(False, profile, mode="none")
        for profile in ("gcc-all", "clang-all"):
            check(False, profile, "write", "downloads")
            check(True, profile, "write", "vendor")
            check(False, profile, "write", "vendor", vendor="false")
            check(False, profile, "write", "core", parent="restored")
            check(True, profile, "write", "core", parent="restored", core="true")

    def test_none_configures_toolchain_and_clears_disk(self):
        action = (ROOT / ".github/actions/setup-build-cache/action.yml").read_text()
        steps = {step.splitlines()[0]: step for step in action.split("    - name: ")[1:]}
        setup = steps["Configure Bazel downloads and toolchain"]
        disk = steps["Select the working disk cache"]
        for name in ("Restore Bazelisk", "Restore Bazel repositories", "Check vendor space"):
            self.assertIn("inputs.cache-mode != 'none'", steps[name])
        self.assertIn("CACHE_MODE: ${{ inputs.cache-mode }}", setup)
        self.assertIn("${{ inputs.cache-mode != 'none' &&", disk)
        env = dict(self.env, HOME=str(self.base), RUNNER_OS="Linux", PROFILE="new-pb",
                   CACHE_MODE="none", USE_DISK="false", USE_BAZEL_VERSION="8.3.1",
                   GITHUB_ENV=str(self.base / "env"), GITHUB_OUTPUT=str(self.base / "out"))
        for step in (setup, disk):
            self.assertIn("if: inputs.kind == 'bazel'\n", step)
            script = textwrap.dedent(step.split("run: |\n")[1])
            subprocess.run(["bash", "-e", "-c", script], cwd=ROOT, env=env, check=True)
        settings = dict(s.split("=", 1) for s in (self.base / "env").read_text().splitlines())
        self.assertEqual(settings["BRPC_BAZEL_PROFILE"], "new-pb")
        self.assertEqual((settings["CC"], settings["CXX"]), ("clang", "clang++"))
        self.assertEqual(settings["USE_BAZEL_VERSION"], "8.3.1")
        self.assertEqual(settings["PATH"].split(os.pathsep)[0], str(self.base))
        self.assertEqual(settings["BRPC_BAZEL_DISK_CACHE"], "")
        self.assertFalse(any(name.startswith("BAZELISK_HOME") for name in settings))
        self.assertFalse((self.base / "out").exists())
        self.assertEqual((self.base / ".bazelrc").read_text().splitlines(), [
            "common --experimental_repository_downloader_retries=5", "common --http_connector_attempts=10",
            "test --cache_test_results=no", "build --remote_download_outputs=all"])

    def test_unset_disk_runs_without_prebuild(self):
        del self.env["BRPC_BAZEL_DISK_CACHE"]
        status, commands = self.build("gcc-ut")
        self.assertEqual(status, 0)
        self.assertEqual([cmd.split()[0] for cmd in commands], ["fetch", "test"])
        self.assertNotIn("--disk_cache", " ".join(commands))

    def test_retries_prebuild_then_uncached_test(self):
        status, commands = self.build("new-pb", RETRY="fetch")
        self.assertEqual(status, 0)
        self.assertEqual(commands[1:9:3], ["shutdown", "shutdown", "shutdown"])
        self.assertEqual(commands[2:9:3], ["sleep 5", "sleep 15", "sleep 30"])
        prebuild, test = commands[-2:]
        self.assertIn("build --config=test", prebuild)
        self.assertIn("--disk_cache=", prebuild)
        self.assertIn("//:brpc", prebuild)
        self.assertFalse(self.disk.exists())
        self.assertNotIn("--disk_cache", test)
        self.assertIn("test --test_output=errors --local_test_jobs=3", test)
        self.assertIn("//test/...", test)
        for cmd in (prebuild, test):
            self.assertIn("--define with_bthread_tracer=true", cmd)
            self.assertIn("--define with_babylon_counter=true", cmd)

    def test_compile_and_test_errors_propagate(self):
        status, commands = self.build("gcc-ut", FAIL="build")
        self.assertEqual(status, 42)
        self.assertEqual(len(commands), 2)
        self.assertTrue(self.disk.exists())
        status, commands = self.build("gcc-ut", FAIL="test")
        self.assertEqual(status, 42)
        self.assertEqual(len(commands), 5)
        self.assertFalse(self.disk.exists())

    def test_rdma_targets(self):
        status, commands = self.build("rdma")
        self.assertEqual(status, 0)
        self.assertEqual(commands[-1].count("//test:"), 7)
        self.assertNotIn("--disk_cache", commands[-1])
        self.assertIn("--config=test --config=rdma", commands[-1])
        self.assertFalse(self.disk.exists())
        self.assertNotIn("clean --expunge", commands)

    def test_all_options_reuse_prebuild_cache_only_for_external(self):
        status, commands = self.build("clang-all")
        self.assertEqual(status, 0)
        self.assertTrue(self.disk.is_dir())
        prebuild, full = commands[-2:]
        self.assertIn(f"--disk_cache={self.disk}", prebuild)
        self.assertNotIn("--disk_cache", full)
        self.assertEqual(prebuild.split(" --disk_cache=")[0], full.split(" -- ")[0])
        self.assertIn("--define with_asan=true", full)
        self.assertIn("-- //:brpc //example/... //test:brpc_flatbuffers_rdma_unittest", full)

        status, commands = self.build("clang-all", "external")
        self.assertEqual(status, 0)
        clean, fetch, build = commands[3:]
        self.assertEqual(clean, "clean --expunge")
        flags = full.split(" -- ")[0]
        self.assertEqual(fetch, flags.replace("build ", "build --nobuild ", 1) + " -- //...")
        self.assertEqual(build, f"{flags} --disk_cache={self.disk} "
                         f"--build_event_json_file={self.base}/external.bep -- //...")
        self.assertEqual((self.base / "cwd").read_text().splitlines()[-3:],
                         [str(ROOT), str(ROOT / policy.EXAMPLE), str(ROOT / policy.EXAMPLE)])
        self.assertEqual((self.base / "with-disk").read_text().splitlines(), commands)
        self.assertIn("`external` recorded 7 disk cache hits", (self.base / "report").read_text())
        self.assertFalse(self.disk.exists())

    def test_low_space_after_prebuild_drops_cache_before_root(self):
        status, commands = self.build("gcc-all", FREE_GIB="5")
        self.assertEqual(status, 0)
        self.assertIn("::notice::Skipping external due to low disk space", self.stdout)
        self.assertFalse(self.disk.exists())
        self.assertEqual((self.base / "with-disk").read_text().splitlines(), commands[:-1])
        status, commands = self.build("gcc-all", "external")
        self.assertEqual(status, 0)
        self.assertEqual(commands[-3], "clean --expunge")
        self.assertNotIn("--disk_cache", " ".join(commands[2:]))
        self.assertFalse((self.base / "external.bep").exists())

    def test_low_space_after_expunge_drops_cache_before_external(self):
        status, root = self.build("gcc-all")
        self.assertEqual(status, 0)
        self.assertTrue(self.disk.is_dir())
        status, commands = self.build("gcc-all", "external", FREE_GIB="5")
        self.assertEqual(status, 0)
        self.assertIn("::notice::Skipping external due to low disk space", self.stdout)
        self.assertEqual(commands[len(root)], "clean --expunge")
        self.assertEqual((self.base / "with-disk").read_text().splitlines(), root + ["clean --expunge"])
        self.assertNotIn("--disk_cache", " ".join(commands[len(root):]))
        self.assertTrue(commands[-1].endswith(" -- //..."))
        self.assertFalse((self.base / "external.bep").exists())
        self.assertFalse(self.disk.exists())

    def test_all_options_failures_drop_cache_and_preserve_status(self):
        for stage, failure in (("run", dict(FAIL="fetch")),
                               ("run", dict(FAIL="build")),
                               ("run", dict(FAIL_TARGET="//test:brpc_flatbuffers_rdma_unittest")),
                               ("external", dict(FAIL="clean")),
                               ("external", dict(FAIL="build"))):
            with self.subTest(stage=stage, failure=failure):
                self.disk.mkdir(exist_ok=True)
                status, _ = self.build("gcc-all", stage, **failure)
                self.assertEqual(status, 42)
                self.assertFalse(self.disk.exists())

    def test_failed_external_reports_metrics_and_preserves_exit_code(self):
        status, _ = self.build("clang-all", "external", FAIL_TARGET="//...")
        self.assertEqual(status, 42)
        self.assertIn("`external` recorded 7 disk cache hits", (self.base / "report").read_text())
        self.assertFalse(self.disk.exists())

    def test_failed_external_with_corrupt_bep_preserves_exit_code(self):
        status, _ = self.build("clang-all", "external", FAIL_TARGET="//...", CORRUPT_BEP="true")
        self.assertEqual(status, 42)
        self.assertIn(f"::warning::Could not summarize {self.base}/external.bep", self.stdout)
        self.assertFalse(self.disk.exists())

    def test_external_without_disk_still_expunges_root(self):
        del self.env["BRPC_BAZEL_DISK_CACHE"]
        for env in ({}, {"BRPC_BAZEL_DISK_CACHE": ""}):
            with self.subTest(env=env):
                status, commands = self.build("gcc-all", "external", **env)
                self.assertEqual(status, 0)
                self.assertNotIn("--disk_cache", " ".join(commands))
                self.assertEqual(commands[-3], "clean --expunge")
                self.assertTrue(commands[-2].startswith("build --nobuild "))
                self.assertEqual(commands[-2].replace(" --nobuild", "", 1), commands[-1])
        self.assertEqual((self.base / "cwd").read_text().splitlines(),
                         [str(ROOT), str(ROOT / policy.EXAMPLE), str(ROOT / policy.EXAMPLE)] * 2)
        self.assertFalse((self.base / "external.bep").exists())

    def test_linux_downloads_analyze_conditional_dependencies(self):
        status, commands = self.build("gcc-ut", "downloads")
        self.assertEqual(status, 0)
        args = " ".join(commands)
        for repo in ("@openssl", "@boringssl", "@com_github_google_flatbuffers", "@org_apache_thrift"):
            self.assertIn(f"--repo={repo}", args)
        self.assertIn("--define=BRPC_WITH_GOOGLE_CRC32C=true", commands[1])
        root, example = commands[-2:]
        self.assertTrue(root.startswith("build --nobuild "))
        self.assertIn("//example/...", root)
        self.assertTrue(example.endswith(" -- //..."))
        self.assertEqual(root.split(" -- ")[0], example.split(" -- ")[0])
        for flag in ("with_glog", "with_babylon_counter", "with_bthread_tracer", "BRPC_WITH_BORINGSSL"):
            self.assertIn(f"--define {flag}=true", root)

    def assert_openssl_only(self, commands):
        args = " ".join(commands)
        self.assertIn("--repo=@openssl", args)
        for repo in ("@boringssl", "@com_github_google_flatbuffers", "@org_apache_thrift"):
            self.assertNotIn(repo, args)

    def test_new_pb_downloads_use_test_flags(self):
        status, commands = self.build("new-pb", "downloads")
        self.assertEqual(status, 0)
        self.assertEqual(len(commands), 2)
        self.assert_openssl_only(commands)
        test_fetch = next(cmd for cmd in commands if "//test/..." in cmd)
        for flag in ("--config=rdma", "--config=ubring", "with_babylon_counter=true", "with_bthread_tracer=true"):
            self.assertIn(flag, test_fetch)
        self.assertNotIn("with_glog=true", " ".join(commands))

    def test_macos_downloads_skip_example(self):
        status, commands = self.build("macos", "downloads")
        self.assertEqual(status, 0)
        self.assertEqual(len(commands), 2)
        self.assert_openssl_only(commands)
        self.assertTrue(commands[-1].endswith(" //:brpc"))

    def test_flatbuffers_retries_version_before_starting_gate(self):
        status, commands = self.build("flatbuffers", FAIL="--version")
        self.assertEqual(status, 42)
        self.assertEqual(commands[::2], ["--version"] * 4)
        self.assertEqual(commands[1::2], ["sleep 5", "sleep 15", "sleep 30"])

    def test_flatbuffers_batch_retries_fetch_and_caches_only_test(self):
        wrapper = self.base / "fb-bin/bazel"
        wrapper.parent.mkdir()
        wrapper.symlink_to(SCRIPTS / "bazel_ci.sh")
        (self.base / "MODULE.bazel.lock").write_text("root lock")
        checkout = self.base / "checkout"
        checkout.mkdir()
        startup = ["--batch", f"--output_user_root={self.base}/output"]
        args = ["--define=BRPC_WITH_FLATBUFFERS=true", "//test:brpc_flatbuffers_unittest"]
        env = dict(self.env, PATH=f"{wrapper.parent}:{self.env['PATH']}",
                   GITHUB_WORKSPACE=str(self.base), RETRY="fetch")
        subprocess.run(["bazel", *startup, "test", *args], cwd=checkout, env=env,
                       check=True, capture_output=True, timeout=10)
        self.assertEqual((checkout / "MODULE.bazel.lock").read_text(), "root lock")
        fetch = " ".join([*startup, "fetch", *args])
        test = " ".join([*startup, "test", *args, f"--disk_cache={self.disk}",
                         f"--build_event_json_file={self.base}/flatbuffers.bep"])
        self.assertEqual((self.base / "log").read_text().splitlines(),
                         [fetch, "sleep 5", fetch, "sleep 15", fetch, "sleep 30", fetch, test])

    def test_non_write_modes_skip_download_publication(self):
        for mode in ("none", "read"):
            with self.subTest(mode=mode):
                env = dict(self.env, HOME=str(self.base), CACHE_MODE=mode, LAYER="downloads",
                           REPO_MB="610", BAZELISK_MB="90", GITHUB_OUTPUT=str(self.base / "out"))
                subprocess.run([SCRIPTS / "bazel_warmup.sh"], cwd=ROOT, env=env, check=True)
                self.assertFalse((self.base / "log").exists())
                self.assertFalse((self.base / "out").exists())

    def test_over_budget_download_is_not_admitted(self):
        cache = self.base / ".cache/brpc-ci/bazel/bazelisk"
        cache.mkdir(parents=True)
        (cache / "binary").write_bytes(b"bazel")
        output = self.base / "out"
        output.touch()
        for limit, expected in ((1, ""), (90, "bazelisk=true\n")):
            subprocess.run([SCRIPTS / "bazel_warmup.sh"], cwd=ROOT, check=True, capture_output=True,
                           env=dict(self.env, HOME=str(self.base), CACHE_MODE="write", LAYER="downloads",
                                    GITHUB_OUTPUT=str(output),
                                    REPO_MB="0", BAZELISK_MB=str(limit), RETRY="--version"))
            self.assertEqual(output.read_text(), expected)
        self.assertEqual((self.base / "log").read_text().splitlines()[1:6:2],
                         ["sleep 5", "sleep 15", "sleep 30"])

    def test_linux_system_headers_stay_aligned_across_bazel_stages(self):
        maintenance = (ROOT / ".github/workflows/ci-cache-maintenance.yml").read_text()
        self.assertIn("if: runner.os == 'Linux' && matrix.layer != 'downloads'", maintenance)
        linux_ci = (ROOT / ".github/workflows/ci-linux.yml").read_text()
        for job in ("gcc-unittest-with-bazel", "clang-unittest-with-bazel",
                    "clang-unittest-bazel-with-babylon-and-new-pb"):
            section = linux_ci.split(f"  {job}:\n", 1)[1].split("\n\n  ", 1)[0]
            self.assertIn("uses: ./.github/actions/install-essential-dependencies", section)
            self.assertIn('dev-packages: "false"', section)

        action = (ROOT / ".github/actions/install-essential-dependencies/action.yml").read_text()
        self.assertIn('  dev-packages:\n    description: Install system C++ development headers for Make/CMake builds\n'
                      '    required: false\n    default: "true"\n', action)
        self.assertIn("DEV_PACKAGES: ${{ inputs.dev-packages }}", action)
        self.assertIn("EXTRA_PACKAGES: ${{ inputs.extra-packages }}", action)
        script = textwrap.dedent(action.split("      run: |\n", 1)[1].split("\n      shell: bash", 1)[0])
        for name in ("sudo", "apt-get"):
            tool = self.base / name
            tool.write_text('#!/usr/bin/env bash\nif [[ "${0##*/}" == sudo ]]; then exec "$@"; fi\n'
                            'echo "$@" >> "$RUNNER_TEMP/apt"\n')
            tool.chmod(0o755)

        def run_install(dev_packages, extra=""):
            apt_log = self.base / "apt"
            apt_log.unlink(missing_ok=True)
            result = subprocess.run(["bash", "-euo", "pipefail", "-c", script], cwd=ROOT,
                                    capture_output=True, text=True,
                                    env=dict(self.env, DEV_PACKAGES=dev_packages, EXTRA_PACKAGES=extra))
            return result, apt_log.read_text().splitlines() if apt_log.exists() else []

        res, lines = run_install("false")
        self.assertEqual(res.returncode, 0)
        self.assertEqual(lines, ["update", "install -y redis-server mysql-server libibverbs-dev"])

        res, lines = run_install("true", "ccache\nclang-12")
        self.assertEqual(res.returncode, 0)
        self.assertEqual(lines[0], "update")
        for pkg in ("libprotobuf-dev", "libgflags-dev", "libleveldb-dev", "libssl-dev", "ccache", "clang-12"):
            self.assertIn(pkg, lines[1].split())

        res, _ = run_install("invalid")
        self.assertNotEqual(res.returncode, 0)


if __name__ == "__main__":
    unittest.main()
