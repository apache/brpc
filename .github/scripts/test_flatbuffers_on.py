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

import argparse
import base64
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import signal
import select
import subprocess
import sys
import time
import tarfile
import tempfile
import unittest
from unittest import mock
import xml.etree.ElementTree as ET

SCRIPT = Path(__file__).with_name("flatbuffers-on.py")
SPEC = importlib.util.spec_from_file_location("flatbuffers_on", SCRIPT)
gate = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(gate)


class GateTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.listing = self.root / "list.txt"
        self.listing.write_text("Suite.\n  First\n  Second\n")
        self.xml = self.root / "tests.xml"

    def report(self, names=("First", "Second"), **attributes):
        root = ET.Element("testsuites", tests=str(len(names)), failures="0", errors="0", disabled="0")
        root.attrib.update(attributes)
        suite = ET.SubElement(root, "testsuite", name="Suite")
        for name in names:
            ET.SubElement(suite, "testcase", classname="Suite", name=name,
                          status="run", result="completed")
        ET.ElementTree(root).write(self.xml)
        return root

    def save(self, root):
        ET.ElementTree(root).write(self.xml)

    def test_successful_report_matches_discovery(self):
        self.report()
        self.assertEqual(2, gate.verify_gtests(self.xml, self.listing)["executed"])

    def test_newly_discovered_case_is_accepted_when_executed(self):
        self.listing.write_text("Suite.\n  First\n  Second\n  Third\n")
        self.report(("Third", "First", "Second"))
        self.assertEqual({"executed": 3, "failed": 0, "skipped": 0},
                         gate.verify_gtests(self.xml, self.listing))

    def test_parameterized_listing(self):
        self.assertEqual({"Typed/0.Works/1"}, gate.list_gtests(
            "Running main from gtest\nTyped/0. # TypeParam = int\n  Works/1 # GetParam = 1\n"))

    def test_empty_or_disabled_listing_rejected(self):
        for text in ("", "no tests", "DISABLED_Suite.\n  Test\n", "Suite.\n  DISABLED_Test\n"):
            with self.subTest(text=text), self.assertRaises(ValueError):
                gate.list_gtests(text)

    def test_duplicate_listing_rejected(self):
        with self.assertRaises(ValueError):
            gate.list_gtests("Suite.\n  First\n  First\n")

    def test_empty_or_missing_xml_rejected(self):
        with self.assertRaises(ValueError):
            gate.verify_gtests(self.xml, self.listing)
        self.report(())
        with self.assertRaises(ValueError):
            gate.verify_gtests(self.xml, self.listing)

    def test_filtered_report_identifies_missing_case(self):
        self.report(("First",))
        with self.assertRaises(ValueError) as error:
            gate.verify_gtests(self.xml, self.listing)
        self.assertIn("discovered=2", str(error.exception))
        self.assertIn("executed=1", str(error.exception))
        self.assertIn("missing=Suite.Second", str(error.exception))

    def test_same_count_different_names_rejected(self):
        self.report(("First", "Third"))
        with self.assertRaises(ValueError) as error:
            gate.verify_gtests(self.xml, self.listing)
        self.assertIn("missing=Suite.Second", str(error.exception))
        self.assertIn("unexpected=Suite.Third", str(error.exception))

    def test_failure_error_skip_disabled_rejected(self):
        for tag, attribute in (("failure", "failures"), ("error", "errors"), ("skipped", "skipped")):
            root = self.report(**{attribute: "1"})
            ET.SubElement(next(root.iter("testcase")), tag)
            self.save(root)
            with self.subTest(tag=tag), self.assertRaisesRegex(ValueError, r"Suite\.First reported " + tag):
                gate.verify_gtests(self.xml, self.listing)
        for attribute in ("failures", "errors", "disabled", "skipped"):
            self.report(**{attribute: "1"})
            with self.subTest(attribute=attribute), self.assertRaises(ValueError):
                gate.verify_gtests(self.xml, self.listing)

    def test_unexecuted_and_duplicate_cases_rejected(self):
        root = self.report()
        next(root.iter("testcase")).set("status", "notrun")
        self.save(root)
        with self.assertRaisesRegex(ValueError, r"Suite\.First"):
            gate.verify_gtests(self.xml, self.listing)
        self.report(("First", "Second", "First"))
        with self.assertRaisesRegex(ValueError, r"duplicate=Suite\.First"):
            gate.verify_gtests(self.xml, self.listing)

    def test_incorrect_root_count_rejected(self):
        self.report(tests="999")
        with self.assertRaisesRegex(ValueError, "tests=999"):
            gate.verify_gtests(self.xml, self.listing)

    @mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true"})
    def test_actions_annotates_failure_and_preserves_original_message(self):
        work = self.root / "work"
        argv = [str(SCRIPT), "--build-system", "cmake", "--work", str(work)]
        message = "missing=Suite.Second\r\n50% executed"
        with mock.patch.object(sys, "argv", argv), mock.patch.object(sys, "stdout", io.StringIO()) as out:
            with mock.patch.object(gate.Runner, "run", side_effect=ValueError(message)):
                self.assertEqual(1, gate.main())
        self.assertEqual("::error::FlatBuffers ON gate failed: missing=Suite.Second%0D%0A50%25 executed\n",
                         out.getvalue())
        self.assertEqual(message.encode() + b"\n", (work / "evidence/failure.txt").read_bytes())

    def test_ctest_requires_runtime_and_acceptance(self):
        self.report(("acceptance", "runtime"))
        self.assertEqual(2, gate.verify_ctest(self.xml, {"acceptance", "runtime"})["executed"])
        self.report(("acceptance",))
        with self.assertRaises(ValueError):
            gate.verify_ctest(self.xml, {"acceptance", "runtime"})

    def test_layout_must_match_between_on_and_off(self):
        body = "brpc::Channel size=360 align=8\nbrpc::Server size=10816 align=64\n"
        on = "BRPC_WITH_FLATBUFFERS=1\n" + body
        off = "BRPC_WITH_FLATBUFFERS=0\n" + body
        self.assertEqual(2, gate.compare_layouts(on, off)["entries"])
        for bad_on, bad_off in ((on, off.replace("360", "368")),
                                (on, on), (off, off), ("", off),
                                ("BRPC_WITH_FLATBUFFERS=1\n", "BRPC_WITH_FLATBUFFERS=0\n")):
            with self.assertRaises(ValueError):
                gate.compare_layouts(bad_on, bad_off)

    def archive(self, name="pkg/file", link=False):
        path = self.root / "archive.tar.gz"
        with tarfile.open(path, "w:gz") as archive:
            info = tarfile.TarInfo(name)
            if link:
                info.type = tarfile.SYMTYPE
                info.linkname = "/outside"
                archive.addfile(info)
            else:
                info.size = 4
                archive.addfile(info, io.BytesIO(b"data"))
        return path, hashlib.sha256(path.read_bytes()).hexdigest()

    def test_pinned_archive_extracts(self):
        path, digest = self.archive()
        extracted = gate.extract_archive(path, digest, self.root / "extract", "pkg")
        self.assertEqual(b"data", (extracted / "file").read_bytes())

    def test_archive_checksum_paths_and_links_rejected(self):
        path, _ = self.archive()
        with self.assertRaises(ValueError):
            gate.extract_archive(path, "0" * 64, self.root / "extract", "pkg")
        for name, link in (("../outside", False), ("pkg/../outside", False),
                           ("/absolute", False), ("wrong/file", False), ("pkg/link", True)):
            path, digest = self.archive(name, link)
            with self.subTest(name=name), self.assertRaises(ValueError):
                gate.extract_archive(path, digest, self.root / "extract", "pkg")
            self.assertFalse((self.root / "extract").exists())

    def linked_archive(self, entries):
        path = self.root / "linked.tar.gz"
        with tarfile.open(path, "w:gz") as archive:
            for name, target in entries:
                info = tarfile.TarInfo(name)
                if target is not None:
                    info.type = tarfile.SYMTYPE
                    info.linkname = target
                    archive.addfile(info)
                else:
                    info.size = 4
                    archive.addfile(info, io.BytesIO(b"data"))
        return path, hashlib.sha256(path.read_bytes()).hexdigest()

    def test_internal_archive_symlinks_extract_after_data(self):
        path, digest = self.linked_archive([
            ("pkg/java/src/test/java/Example", "../../../../tests/Example"),
            ("pkg/ts/package.json", "../package.json"),
            ("pkg/tests/Example/schema.fbs", None), ("pkg/package.json", None)])
        extracted = gate.extract_archive(path, digest, self.root / "extract", "pkg")
        self.assertTrue((extracted / "java/src/test/java/Example").is_symlink())
        self.assertEqual(b"data", (extracted / "java/src/test/java/Example/schema.fbs").read_bytes())
        self.assertEqual(b"data", (extracted / "ts/package.json").read_bytes())

    def test_escaping_chained_and_ancestor_links_rejected(self):
        cases = [
            [("pkg/link", "../../outside")], [("pkg", ".")],
            [("pkg/link", "next"), ("pkg/next", "file"), ("pkg/file", None)],
            [("pkg/dir", "target"), ("pkg/dir/file", None)],
            [("pkg/a", "."), ("pkg/link", "nested/../a/../outside")],
        ]
        for entries in cases:
            path, digest = self.linked_archive(entries)
            with self.subTest(entries=entries), self.assertRaises(ValueError):
                gate.extract_archive(path, digest, self.root / "extract", "pkg")
            self.assertFalse((self.root / "extract").exists())

    def test_duplicate_archive_members_rejected(self):
        path, digest = self.linked_archive([("pkg/file", None), ("pkg/file", None)])
        with self.assertRaises(ValueError):
            gate.extract_archive(path, digest, self.root / "extract", "pkg")
        self.assertFalse((self.root / "extract").exists())

    def runner(self):
        source = self.root / "source"
        source.mkdir()
        return gate.Runner(argparse.Namespace(source=source, work=self.root / "work",
                           build_system="cmake", dependency_prefix=[]))

    def test_work_directory_is_exclusive(self):
        runner = self.runner()
        with self.assertRaises(FileExistsError):
            gate.Runner(runner.args)

    def test_filter_environment_is_reset(self):
        with mock.patch.dict(os.environ, {"GTEST_FILTER": "Wrong.*", "GTEST_SHARD_INDEX": "2"}):
            runner = self.runner()
        self.assertEqual("*", runner.env["GTEST_FILTER"])
        self.assertNotIn("GTEST_SHARD_INDEX", runner.env)

    def test_work_inside_checkout_rejected(self):
        source = self.root / "checkout"
        source.mkdir()
        args = argparse.Namespace(source=source, work=source / "build", build_system="cmake", dependency_prefix=[])
        with self.assertRaises(ValueError):
            gate.Runner(args)

    def test_archive_cache_dir_inside_checkout_rejected(self):
        source = self.root / "checkout"
        source.mkdir()
        args = argparse.Namespace(source=source, work=self.root / "work",
                                  archive_cache_dir=source / "cache",
                                  build_system="cmake", dependency_prefix=[])
        with self.assertRaises(ValueError):
            gate.Runner(args)

    def test_download_reuses_verified_cached_archive(self):
        cache_dir = self.root / "cache"
        cache_dir.mkdir()
        payload, digest = self.archive(name="pkg-1.0/file")
        cached = cache_dir / "pkg-1.0.tar.gz"
        cached.write_bytes(payload.read_bytes())
        runner = self.runner()
        runner.archive_cache_dir = cache_dir
        with mock.patch.object(runner, "step") as step:
            extracted = runner.download("pkg", "1.0", digest)
        step.assert_not_called()
        self.assertEqual(b"data", (extracted / "file").read_bytes())

    def test_download_replaces_corrupt_cache_and_retries_transient_failure(self):
        cache_dir = self.root / "cache"
        cache_dir.mkdir()
        payload, digest = self.archive(name="pkg-1.0/file")
        cached = cache_dir / "pkg-1.0.tar.gz"
        cached.write_bytes(b"corrupt")
        runner = self.runner()
        runner.archive_cache_dir = cache_dir
        attempts = []

        def fake_step(name, command, timeout=240):
            attempts.append((name, command))
            out = Path(command[command.index("--output") + 1])
            if len(attempts) <= 2:
                out.write_bytes(b"partial")
                raise RuntimeError(name + " failed")
            out.write_bytes(payload.read_bytes())

        with mock.patch.object(gate, "DOWNLOAD_RETRY_DELAY", 0):
            with mock.patch.object(runner, "step", side_effect=fake_step):
                extracted = runner.download("pkg", "1.0", digest)

        self.assertEqual(3, len(attempts))
        self.assertIn("--speed-time", attempts[0][1])
        self.assertIn("--speed-limit", attempts[0][1])
        self.assertEqual(b"data", (extracted / "file").read_bytes())
        self.assertEqual(payload.read_bytes(), cached.read_bytes())
        self.assertEqual([], list(cache_dir.glob("*.tmp.*")))

    def test_download_fails_after_exhausting_retries(self):
        cache_dir = self.root / "cache"
        cache_dir.mkdir()
        runner = self.runner()
        runner.archive_cache_dir = cache_dir
        with mock.patch.object(gate, "DOWNLOAD_RETRY_DELAY", 0):
            with mock.patch.object(runner, "step", side_effect=RuntimeError("curl exit 56")) as step:
                with self.assertRaisesRegex(RuntimeError, "curl exit 56"):
                    runner.download("pkg", "1.0", "0" * 64)
        self.assertEqual(gate.DOWNLOAD_MAX_ATTEMPTS, step.call_count)
        self.assertFalse((cache_dir / "pkg-1.0.tar.gz").exists())
        self.assertEqual([], list(cache_dir.glob("*.tmp.*")))

    def test_download_cleans_temp_file_on_keyboard_interrupt(self):
        cache_dir = self.root / "cache"
        cache_dir.mkdir()
        runner = self.runner()
        runner.archive_cache_dir = cache_dir

        def fake_step(name, command, timeout=240):
            out = Path(command[command.index("--output") + 1])
            out.write_bytes(b"partial")
            raise KeyboardInterrupt()

        with mock.patch.object(runner, "step", side_effect=fake_step):
            with self.assertRaises(KeyboardInterrupt):
                runner.download("pkg", "1.0", "0" * 64)
        self.assertFalse((cache_dir / "pkg-1.0.tar.gz").exists())
        self.assertEqual([], list(cache_dir.glob("*.tmp.*")))

    def test_source_directory_link_cannot_escape_checkout(self):
        runner = self.runner()
        outside = self.root / "outside"
        outside.mkdir()
        (outside / "file").write_text("must not be copied")
        (runner.source / "link").symlink_to(outside, target_is_directory=True)
        self.listing.write_bytes(b"link/file\0")
        with mock.patch.object(runner, "step", return_value=self.listing):
            with self.assertRaises(ValueError):
                runner.copy_source()
        self.assertFalse((runner.work / "source/link/file").exists())

    def test_source_internal_relative_file_symlink_is_preserved(self):
        runner = self.runner()
        (runner.source / "AGENTS.md").write_text("agent guide")
        (runner.source / "CLAUDE.md").symlink_to("AGENTS.md")
        (runner.source / "docs").mkdir()
        (runner.source / "docs/guide.md").symlink_to("../AGENTS.md")
        self.listing.write_bytes(b"CLAUDE.md\0docs/guide.md\0AGENTS.md\0")
        with mock.patch.object(runner, "step", return_value=self.listing):
            destination = runner.copy_source()
        self.assertFalse((destination / "AGENTS.md").is_symlink())
        for rel, target in (("CLAUDE.md", "AGENTS.md"), ("docs/guide.md", "../AGENTS.md")):
            copied = destination / rel
            self.assertTrue(copied.is_symlink())
            self.assertEqual(target, os.readlink(copied))
            self.assertEqual("agent guide", copied.read_text())

    def test_source_unsafe_file_symlinks_rejected(self):
        outside = self.root / "outside"
        outside.mkdir()
        outside_file = outside / "secret.txt"
        outside_file.write_text("must not be copied")
        cases = (
            ("absolute", str(outside_file)),
            ("escaping", "../../outside/secret.txt"),
            ("reentering", "../source/AGENTS.md"),
            ("dangling", "missing.txt"),
            ("directory", "subdir"),
            ("chained", "next.md"),
            ("excluded_target", "ignored.txt"),
        )
        for case, link_target in cases:
            with self.subTest(case=case):
                case_root = self.root / ("case-" + case)
                source = case_root / "source"
                source.mkdir(parents=True)
                (source / "AGENTS.md").write_text("agent guide")
                (source / "ignored.txt").write_text("excluded from git ls-files")
                (source / "subdir").mkdir()
                (source / "next.md").symlink_to("AGENTS.md")
                bad_link = source / "bad_link"
                bad_link.symlink_to(link_target, target_is_directory=(case == "directory"))
                listing = case_root / "list.txt"
                listing.write_bytes(b"AGENTS.md\0bad_link\0")
                runner = gate.Runner(argparse.Namespace(
                    source=source, work=case_root / "work",
                    build_system="cmake", dependency_prefix=[]))
                with mock.patch.object(runner, "step", return_value=listing):
                    with self.assertRaises(ValueError):
                        runner.copy_source()
                self.assertFalse(os.path.lexists(runner.work / "source/bad_link"))
        with self.subTest(case="internal_dir_symlink_ancestor"):
            case_root = self.root / "case-ancestor"
            source = case_root / "source"
            source.mkdir(parents=True)
            (source / "real_dir").mkdir()
            (source / "real_dir/file.txt").write_text("data")
            (source / "dir_link").symlink_to("real_dir", target_is_directory=True)
            listing = case_root / "list.txt"
            listing.write_bytes(b"dir_link/file.txt\0")
            runner = gate.Runner(argparse.Namespace(
                source=source, work=case_root / "work",
                build_system="cmake", dependency_prefix=[]))
            with mock.patch.object(runner, "step", return_value=listing):
                with self.assertRaises(ValueError):
                    runner.copy_source()
            self.assertFalse(os.path.lexists(runner.work / "source/dir_link"))

    def test_cmake_uses_explicit_openssl_prefix(self):
        runner = self.runner()
        runner.args.protoc = None
        self.assertFalse(any(option.startswith("-DOPENSSL_ROOT_DIR=")
                             for option in runner.common_cmake()))
        prefix = self.root / "openssl"
        (prefix / "include/openssl").mkdir(parents=True)
        (prefix / "include/openssl/ssl.h").write_text("header fixture")
        runner.prefixes = [self.root / "unrelated", prefix]
        self.assertIn("-DOPENSSL_ROOT_DIR=" + str(prefix), runner.common_cmake())

    def test_cmake_google_crc32c_is_opt_in(self):
        runner = self.runner()
        runner.args.protoc = None
        runner.gtest = self.root / "gtest"
        runner.fb = self.root / "flatbuffers"
        runner.flatc = runner.fb / "bin/flatc"
        for enabled in (False, True):
            with self.subTest(enabled=enabled):
                runner.args.with_google_crc32c = enabled
                with mock.patch.object(runner, "step", side_effect=InterruptedError) as step:
                    with self.assertRaises(InterruptedError):
                        runner.run_cmake()
                name, command = step.call_args[0]
                self.assertEqual("configure", name)
                self.assertEqual(enabled, "-DWITH_GOOGLE_CRC32C=ON" in command)

    def test_flatbuffers_download_selects_release(self):
        runner = self.runner()
        runner.args.flatbuffers_prefix = None
        runner.env["FB_INSTALL_PREFIX"] = ""
        for requested in (None, "2.0.0", "23.5.26", "25.2.10"):
            with self.subTest(version=requested):
                runner.args.flatbuffers_version = requested
                with mock.patch.object(runner, "download", side_effect=InterruptedError) as download:
                    self.assertRaises(InterruptedError, runner.prepare_dependencies)
                version = requested or "25.2.10"
                download.assert_called_once_with("flatbuffers", version, gate.FLATBUFFERS_RELEASES[version])
                self.assertEqual(runner.fb, runner.work / "dependencies")

    def test_flatbuffers_installs_at_cache_prefix_without_ccache(self):
        runner = self.runner()
        prefix = self.root.resolve() / "fb-deps/flatbuffers-install"
        runner.env["FB_INSTALL_PREFIX"] = str(prefix)
        runner.args.flatbuffers_prefix = None
        runner.args.flatbuffers_version = "25.2.10"
        runner.args.jobs = 2
        with mock.patch.object(runner, "download", return_value=self.root):
            with mock.patch.object(runner, "step", side_effect=[None, None, None, InterruptedError]) as steps:
                self.assertRaises(InterruptedError, runner.prepare_dependencies)
        configure, build, install, check = steps.call_args_list
        self.assertIn("-DCMAKE_INSTALL_PREFIX=" + str(prefix), configure.args[1])
        for step in (configure, build, install):
            self.assertEqual("1", step.kwargs["env"]["CCACHE_DISABLE"])
            self.assertIsNot(runner.env, step.kwargs["env"])
        self.assertEqual(prefix / "bin/flatc", check.args[1][0])

    def test_missing_prebuilt_flatbuffers_does_not_trigger_install(self):
        runner = self.runner()
        runner.args.flatbuffers_prefix = self.root / "missing"
        runner.args.flatbuffers_version = None
        self.assertRaises(FileNotFoundError, runner.prepare_dependencies)

    @mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "false"})
    @mock.patch.object(gate.Runner, "run", gate.Runner.prepare_dependencies)
    def test_flatbuffers_prefix_versions(self):
        prefix = self.root / "provided-fb"
        base = prefix / "include/flatbuffers/base.h"
        base.parent.mkdir(parents=True)
        (prefix / "lib").mkdir()
        (prefix / "lib/libflatbuffers.a").touch()
        version = self.root / "version.log"
        cases = [
            ("2.0.0", "2.0.0", "2.0.0", None),
            ("23.5.26", "23.5.26", None, None),
            ("24.3.25", "24.3.25", None, None),
            ("1.12.0", "1.12.0", None, "2.0 or later"),
            ("2.0.0", "2.0.1", None, "do not match"),
            ("23.5.26", "23.5.26", "25.2.10", "Expected FlatBuffers 25.2.10"),
        ]
        for index, (headers, flatc, requested, error) in enumerate(cases):
            with self.subTest(headers=headers, flatc=flatc, requested=requested):
                parts = zip(("MAJOR", "MINOR", "REVISION"), headers.split("."))
                base.write_text("".join(f"#define FLATBUFFERS_VERSION_{part} {number}\n"
                                        for part, number in parts))
                version.write_text(f"flatc version {flatc}\n")
                work = self.root / str(index)
                argv = [str(SCRIPT), "--build-system", "cmake", "--work", str(work),
                        "--flatbuffers-prefix", str(prefix), "--gtest-source", str(self.root)]
                if requested:
                    argv.extend(["--flatbuffers-version", requested])
                with mock.patch.object(sys, "argv", argv), mock.patch("sys.stderr"):
                    with mock.patch.object(gate.Runner, "step", return_value=version):
                        self.assertEqual(1 if error else 0, gate.main())
                if error:
                    self.assertIn(error, (work / "evidence/failure.txt").read_text())

    def test_bazel_rejects_flatbuffers_options(self):
        argv = [str(SCRIPT), "--build-system", "bazel", "--work", str(self.root / "work")]
        for option in ("--flatbuffers-prefix", "--flatbuffers-version"):
            with mock.patch.object(sys, "argv", argv + [option, "25.2.10"]), mock.patch("sys.stderr"):
                self.assertRaises(SystemExit, gate.main)

    def test_make_builds_supplied_gtest_in_private_prefix(self):
        runner = self.runner()
        prefix = self.root / "provided-fb"
        (prefix / "include/flatbuffers").mkdir(parents=True)
        (prefix / "include/flatbuffers/base.h").write_text(
            "#define FLATBUFFERS_VERSION_MAJOR 25\n#define FLATBUFFERS_VERSION_MINOR 2\n#define FLATBUFFERS_VERSION_REVISION 10\n")
        (prefix / "lib").mkdir()
        (prefix / "lib/libflatbuffers.a").touch()
        source = self.root / "provided-gtest"
        source.mkdir()
        runner.args.build_system = "make"
        runner.args.flatbuffers_prefix = prefix
        runner.args.flatbuffers_version = None
        runner.args.gtest_source = source
        runner.args.jobs = 2
        runner.args.protoc = Path(sys.executable)
        version = self.root / "version.log"
        version.write_text("flatc version 25.2.10\n")
        with mock.patch.object(runner, "step", return_value=version) as step:
            with mock.patch.object(runner, "download") as download:
                runner.prepare_dependencies()
        download.assert_not_called()
        configure = next(call.args[1] for call in step.call_args_list
                         if call.args[0] == "gtest-configure")
        self.assertIn(source.resolve(), configure)
        self.assertIn("-DCMAKE_INSTALL_PREFIX=" + str(runner.work / "gtest-prefix"), configure)
        self.assertEqual(runner.work / "gtest-prefix", runner.prefixes[0])
        self.assertFalse((prefix / "include/gtest").exists())

    def exercise_process_group(self, leader_exits):
        ready = self.root / "child.ready"
        child_code = ("import signal,time,pathlib; signal.signal(signal.SIGTERM, signal.SIG_IGN); "
                      "pathlib.Path(" + repr(str(ready)) + ").touch(); time.sleep(60)")
        leader_code = ("import subprocess,sys,time,pathlib; "
                       "child=subprocess.Popen([sys.executable,'-c'," + repr(child_code) + "], "
                       "stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL); "
                       "print(child.pid,flush=True); "
                       + ("sys.exit(0)" if leader_exits else "time.sleep(60)"))
        process = subprocess.Popen([sys.executable, "-c", leader_code],
                                   stdout=subprocess.PIPE, text=True, start_new_session=True)
        try:
            readable, _, _ = select.select([process.stdout], [], [], 3)
            self.assertTrue(readable, "group leader did not publish child PID")
            child = int(process.stdout.readline())
            deadline = time.monotonic() + 3
            while not ready.exists() and time.monotonic() < deadline:
                time.sleep(0.02)
            self.assertTrue(ready.exists())
            if leader_exits:
                process.wait(timeout=3)
            gate.stop_process(process, grace=0.1)
            deadline = time.monotonic() + 3
            while True:
                result = subprocess.run(["ps", "-o", "stat=", "-p", str(child)],
                                        stdout=subprocess.PIPE, text=True, check=False)
                state = result.stdout.strip()
                if not state or state.startswith("Z"):
                    break
                self.assertLess(time.monotonic(), deadline, "owned child survived cleanup")
                time.sleep(0.02)
        finally:
            gate.signal_group(process, signal.SIGKILL)
            process.wait(timeout=3)
            process.stdout.close()

    def test_cleanup_after_group_leader_exits(self):
        self.exercise_process_group(True)

    def test_cleanup_kills_child_ignoring_term(self):
        self.exercise_process_group(False)

    def test_timeout_is_a_recorded_failure(self):
        runner = self.runner()
        with self.assertRaises(RuntimeError):
            runner.step("timeout", [sys.executable, "-c", "import time; time.sleep(60)"], timeout=0.05)
        self.assertEqual(124, json.loads((runner.evidence / "summary.json").read_text())["steps"][0]["exitcode"])

    def test_flatbuffers_pin_matches_both_bazel_definitions(self):
        root = SCRIPT.resolve().parents[2]
        digest = gate.FLATBUFFERS_RELEASES[gate.FLATBUFFERS_VERSION]
        for filename in ("MODULE.bazel", "WORKSPACE"):
            text = (root / filename).read_text()
            integrity = "sha256-" + base64.b64encode(bytes.fromhex(digest)).decode()
            self.assertTrue(digest in text or integrity in text,
                            filename + ": FlatBuffers checksum differs")
            self.assertTrue("v" + gate.FLATBUFFERS_VERSION + ".tar.gz" in text,
                            filename + ": FlatBuffers version differs")

    def test_fixed_dependencies_save_only_on_trusted_master_misses(self):
        workflow = (SCRIPT.resolve().parents[1] / "workflows/flatbuffers-on.yml").read_text()
        save, = (step for step in workflow.split("\n      - ") if "uses: actions/cache/save@v6" in step)
        condition = save.split("if: >-", 1)[1].split("uses:", 1)[0]
        self.assertEqual(" ".join(condition.split()),
                         "matrix.system != 'bazel' && steps.deps-cache.outputs.cache-hit != 'true' && "
                         "github.repository == 'apache/brpc' && github.ref == 'refs/heads/master' && "
                         "(github.event_name == 'push' || github.event_name == 'schedule' || "
                         "github.event_name == 'workflow_dispatch')")

    def test_workflow_script_paths_and_characters(self):
        root = SCRIPT.resolve().parents[2]
        workflow = (root / ".github/workflows/flatbuffers-on.yml").read_text()
        self.assertFalse(any(ord(char) < 32 and char not in "\n\r\t" for char in workflow))
        for filename in ("flatbuffers-on.py", "test_flatbuffers_on.py"):
            self.assertIn(".github/scripts/" + filename, workflow)
            self.assertTrue((SCRIPT.parent / filename).is_file())
        self.assertNotIn("pull_request_target", workflow)
        for step in workflow.split("\n      - "):
            if "continue-on-error" in step:
                self.assertRegex(step, r"uses: actions/cache/(restore|save)@v6\n")


if __name__ == "__main__":
    unittest.main()
