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

from collections import Counter
from datetime import datetime, timedelta, timezone
import errno
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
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
        rename = os.rename

        def move(src, dst):
            if dst == self.cas:
                raise OSError(errno.EXDEV, "cross-device rename")
            rename(src, dst)

        with mock.patch.object(os, "rename", side_effect=move), self.assertRaises(OSError):
            snapshot.restore(self.base, "vendor", key, VENDOR)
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
            for layer in ("vendor", "core"):
                usage.return_value.free = snapshot.SPACE_GIB[layer] * 1024**3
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


class PolicyTest(TemporaryTest):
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
        with mock.patch.dict(os.environ, HOME=str(self.base)):
            files = (Path("MODULE.bazel.lock"), policy.EXAMPLE / "MODULE.bazel.lock")
            for path in files:
                path.write_text(str(path))
            policy.locks(save=True)
            for path in files:
                path.unlink()
            policy.locks(save=False)
            for path in files:
                self.assertEqual(path.read_text(), str(path))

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

    @classmethod
    def setUpClass(cls):
        cls.profiles = list(policy.planned_keys())
        cls.gcc = cls.profiles[0]

    def cache(self, key, size=10, age=0, ref=gc.MASTER, cache_id=1):
        timestamp = (self.now - timedelta(days=age)).isoformat()
        return dict(id=cache_id, key=key, size_in_bytes=size * policy.MB, ref=ref,
                    created_at=timestamp, last_accessed_at=timestamp)

    def test_gc_allowlist_ttl_and_strict(self):
        keys = ["Linux-bazel-disk-old", "macOS-bazel-disk-old", "brpc-ci-v2-bz-v-old",
                "brpc-ci-v2-bz-c-old", "brpc-ci-v2-dep-x", "brpc-ci-v2-cc-x",
                "Linux-bazel-repository-x", "macOS-bazel-repository-x", "Linux-ccache-x",
                "macOS-ccache-x", "brpc-ci-v2-repo-old", "brpc-ci-v2-bazelisk-old",
                "x-Linux-bazel-disk-old", "brpc-ci-v2-depends-x"]
        entries = [self.cache(key, age=7, cache_id=i) for i, key in enumerate(keys)]
        entries.append(self.cache("Linux-bazel-disk-new", cache_id=99))
        self.assertEqual(gc.inventory(entries)["other"], 20 * policy.MB)
        kept, deleted, dry = gc.collect(entries, self.now, False)
        self.assertCountEqual(deleted, range(4))
        self.assertCountEqual(dry, range(4, 12))
        self.assertEqual(len(kept), 11)
        kept, deleted, dry = gc.collect(entries, self.now, True)
        self.assertCountEqual(deleted, [0, 1, 2, 3, 6, 7, 10, 11])
        self.assertCountEqual(dry, [4, 5, 8, 9])
        self.assertCountEqual([e["id"] for e in kept], [4, 5, 8, 9, 12, 13, 99])

    def test_api_deletes_only_by_exact_id(self):
        entries = [self.cache("Linux-bazel-disk-x", age=8, cache_id=88),
                   self.cache("brpc-ci-v2-cc-x", age=8, cache_id=37)]
        with mock.patch.dict(os.environ, GITHUB_REPOSITORY="apache/brpc", GITHUB_SHA="a" * 40,
                             STRICT_GC="false", GITHUB_OUTPUT=str(self.base / "out"),
                             GITHUB_STEP_SUMMARY=str(self.base / "report")), \
                mock.patch.object(gc, "planned_keys", return_value=[]), \
                mock.patch.object(subprocess, "check_output",
                                  side_effect=["a" * 40 + "\n", "\n".join(map(json.dumps, entries))]) as api, \
                mock.patch.object(subprocess, "run") as delete:
            gc.main()
        self.assertIn("--paginate", api.call_args_list[1].args[0])
        delete.assert_called_once_with(
            ["gh", "api", "--method", "DELETE", "repos/apache/brpc/actions/caches/88"], check=True)
        self.assertIn("warmup=false", (self.base / "out").read_text())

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

    def test_rollback_keeps_exact_core_then_latest_matching_fallback(self):
        k = self.gcc
        prefix = k.core_prefix(SOURCE)
        entries = [
            self.cache(k.vendor_prefix + SOURCE, age=10, cache_id=1),
            self.cache(prefix + k.source, age=9, cache_id=2),
            self.cache(prefix + "d" * 24, age=8, cache_id=3),
            self.cache(prefix + "e" * 24, age=7, cache_id=4),
            self.cache(k.vendor_prefix.replace(k.recipe, "f" * 24) + "c" * 24, age=2, cache_id=5),
            self.cache(k.core_prefix("c" * 24) + k.source, age=2, cache_id=6),
        ]
        for expected in (2, 4):
            kept, deleted, _ = gc.collect(entries, self.now, False, [k])
            self.assertCountEqual([e["id"] for e in kept], [1, expected])
            self.assertTrue({5, 6}.issubset(deleted))
            entries = [e for e in entries if e["id"] != expected]

    def test_rollback_quota_uses_the_restored_generation(self):
        k = self.gcc
        rdma = next(p for p in self.profiles if p.profile == "rdma")
        # Either add RDMA alongside the exact core, or replace a 50 MB
        # fallback. Both reservations land at 7500 MB resident, 1500 MB rotating.
        for source, profiles, target, replaced in (
                (k.source, [k, rdma], "rdma", 0), ("d" * 24, [k], "gcc-ut", 50)):
            entries = [
                self.cache(k.bazelisk), self.cache(k.repo, age=8),
                self.cache(k.vendor_prefix + SOURCE, 100, age=8),
                self.cache(k.core_prefix(SOURCE) + source, 50, age=8),
                self.cache(k.repo_prefix + "f" * 64, 550 - replaced),
                self.cache(k.vendor_prefix.replace(k.recipe, "f" * 24) + "c" * 24, 650),
                self.cache(k.core_prefix("c" * 24) + k.source, 300),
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
        for name, script in {
            "sleep": 'echo "sleep $1" >> "$RUNNER_TEMP/log"',
            "bazel": """
echo "$@" >> "$RUNNER_TEMP/log"
if [[ $1 == "$RETRY" && $(grep -c "^$1" "$RUNNER_TEMP/log") -lt 4 ]]; then
    exit 1
fi
if [[ $1 == "$FAIL" ]]; then exit 42; fi
if [[ $1 == test && -d $BRPC_BAZEL_DISK_CACHE ]]; then exit 43; fi
for arg; do
    if [[ $arg == --build_event_json_file=* ]]; then touch "${arg#*=}"; fi
done
""",
        }.items():
            path = self.base / name
            path.write_text("#!/usr/bin/env bash\n" + script)
            path.chmod(0o755)

    def build(self, profile, *args, **env):
        result = subprocess.run(
            [SCRIPTS / "bazel_ci.sh", *args], cwd=ROOT, capture_output=True, text=True,
            env=dict(os.environ, PATH=f"{self.base}:{os.environ['PATH']}", RUNNER_TEMP=str(self.base),
                     BRPC_BAZEL_PROFILE=profile, BRPC_BAZEL_DISK_CACHE=str(self.disk),
                     GITHUB_STEP_SUMMARY=str(self.base / "report"), **env))
        return result.returncode, (self.base / "log").read_text().splitlines()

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

    def test_all_options_use_same_flags_in_both_phases(self):
        status, commands = self.build("clang-all")
        self.assertEqual(status, 0)
        prebuild, full = commands[-2:]
        self.assertEqual(prebuild.split(" --disk_cache=")[0], full.split(" -- ")[0])
        self.assertIn("--define with_asan=true", full)
        self.assertIn("-- //:brpc //example/... //test:brpc_flatbuffers_rdma_unittest", full)

    def test_linux_downloads_analyze_conditional_dependencies(self):
        status, commands = self.build("gcc-ut", "downloads")
        self.assertEqual(status, 0)
        self.assertIn("--define=BRPC_WITH_GOOGLE_CRC32C=true", commands[1])
        root, example = commands[-2:]
        self.assertTrue(root.startswith("build --nobuild "))
        self.assertIn("//example/...", root)
        self.assertTrue(example.endswith(" -- //..."))
        self.assertEqual(root.split(" -- ")[0], example.split(" -- ")[0])
        for flag in ("with_glog", "with_babylon_counter", "with_bthread_tracer", "BRPC_WITH_BORINGSSL"):
            self.assertIn(f"--define {flag}=true", root)

    def test_new_pb_downloads_use_test_flags(self):
        status, commands = self.build("new-pb", "downloads")
        self.assertEqual(status, 0)
        test_fetch = next(cmd for cmd in commands if "//test/..." in cmd)
        for flag in ("--config=rdma", "--config=ubring", "with_babylon_counter=true", "with_bthread_tracer=true"):
            self.assertIn(flag, test_fetch)
        self.assertNotIn("with_glog=true", " ".join(commands))

    def test_flatbuffers_retries_version_before_starting_gate(self):
        status, commands = self.build("flatbuffers", FAIL="--version")
        self.assertEqual(status, 42)
        self.assertEqual(commands[::2], ["--version"] * 4)
        self.assertEqual(commands[1::2], ["sleep 5", "sleep 15", "sleep 30"])

    def test_over_budget_download_is_not_admitted(self):
        cache = self.base / ".cache/brpc-ci/bazel/bazelisk"
        cache.mkdir(parents=True)
        (cache / "binary").write_bytes(b"bazel")
        output = self.base / "out"
        output.touch()
        for limit, expected in ((1, ""), (90, "bazelisk=true\n")):
            subprocess.run([SCRIPTS / "bazel_warmup.sh"], cwd=ROOT, check=True, capture_output=True,
                           env=dict(os.environ, PATH=f"{self.base}:{os.environ['PATH']}",
                                    HOME=str(self.base), RUNNER_TEMP=str(self.base), LAYER="downloads",
                                    GITHUB_STEP_SUMMARY=str(self.base / "report"), GITHUB_OUTPUT=str(output),
                                    REPO_MB="0", BAZELISK_MB=str(limit), RETRY="--version"))
            self.assertEqual(output.read_text(), expected)
        self.assertEqual((self.base / "log").read_text().splitlines()[1:6:2],
                         ["sleep 5", "sleep 15", "sleep 30"])


if __name__ == "__main__":
    unittest.main()
