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

"""Pack and consume immutable layers of a Bazel disk cache."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil

# Budget for the unpacked layer and its archive, in addition to the build.
SPACE_GIB = {"vendor": 6 + 3, "core": 6 + 2, "external": 6}
ENTRY = re.compile(r"(ac|cas)/([0-9a-f]{2})/\2[0-9a-f]{62}")


def available(base, layer):
    base.mkdir(parents=True, exist_ok=True)
    return shutil.disk_usage(base).free >= SPACE_GIB[layer] * 1024**3


def inventory(disk):
    """Ignore Bazel's temporary files and metadata. AC names are action keys."""
    files = {}
    for path in disk.rglob("*"):
        name = path.relative_to(disk).as_posix()
        if not ENTRY.fullmatch(name):
            continue
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"Not a regular cache file: {name}")
        digest = hashlib.sha256()
        with path.open("rb") as stream:
            for block in iter(lambda: stream.read(1024 * 1024), b""):
                digest.update(block)
        files[name] = digest.hexdigest()
        if name.startswith("cas/") and files[name] != path.name:
            raise ValueError(f"CAS digest mismatch: {name}")
    return files


def delta(vendor, current):
    # DiskCacheClient.refresh() touches entries even on read hits.
    if not vendor.items() <= current.items():
        raise ValueError("Vendor entries changed or disappeared during core build")
    return {name: current[name] for name in current.keys() - vendor.keys()}


def vendor_id(prefix, files):
    data = prefix.encode() + b"\0" + json.dumps(files, sort_keys=True).encode()
    return hashlib.sha256(data).hexdigest()[:24]


def parent(base, prefix):
    manifest = json.loads((base / "vendor" / "manifest").read_text())
    vendor_prefix, identity = manifest["key"].rsplit("-", 1)
    namespace = vendor_prefix.rsplit("-", 1)[0]
    core = namespace.replace("brpc-ci-v2-bz-v-", "brpc-ci-v2-bz-c-", 1)
    if (identity != vendor_id(vendor_prefix + "-", manifest["files"])
            or not prefix.startswith(f"{core}-{identity}-")):
        raise ValueError("Core prefix does not match its vendor")
    return manifest


def consume(src, dst, files):
    """Move verified entries on one filesystem. Never overwrite the parent."""
    moved = []
    try:
        for name in files:
            target = dst / name
            target.parent.mkdir(parents=True, exist_ok=True)
            if target.exists():
                raise ValueError(f"Overlapping snapshot entry: {name}")
            os.rename(src / name, target)
            moved.append(target)
    except (OSError, ValueError):
        for target in moved:
            target.unlink()
        raise


def pack(base, layer, prefix, source_id=None):
    disk = base / "work" / "disk"
    files = inventory(disk)
    manifest = {}
    if layer == "vendor":
        identity = vendor_id(prefix, files)
    else:
        vendor = parent(base, prefix)
        files = delta(vendor["files"], files)
        manifest["vendor"] = vendor["key"]
        identity = source_id
    if not files:
        raise ValueError(f"Empty {layer} snapshot")
    key = prefix + identity
    consume(disk, base / layer / "disk", files)
    manifest.update(key=key, files=files)
    (base / layer / "manifest").write_text(json.dumps(manifest, sort_keys=True))
    return key


def restore(base, layer, matched_key, prefix):
    staged = base / layer
    manifest = json.loads((staged / "manifest").read_text())
    identity = matched_key[len(prefix):]
    if (not matched_key.startswith(prefix) or not re.fullmatch("[0-9a-f]{24}", identity)
            or manifest["key"] != matched_key):
        raise ValueError("Unexpected snapshot key")
    files = inventory(staged / "disk")
    if not files or files != manifest["files"]:
        raise ValueError("Snapshot inventory mismatch")
    if layer == "vendor":
        if identity != vendor_id(prefix, files):
            raise ValueError("Vendor digest mismatch")
    elif manifest["vendor"] != parent(base, prefix)["key"]:
        raise ValueError("Core belongs to another vendor")
    consume(staged / "disk", base / "work" / "disk", files)
    return identity


def bep_summary(path):
    with path.open() as stream:
        for line in stream:
            metrics = json.loads(line).get("buildMetrics")
            if metrics:
                actions = metrics.get("actionSummary")
                if actions is None:
                    continue
                runners = actions.get("runnerCount", [])
                counts = {r["name"]: int(r.get("count", 0)) for r in runners}
                hits = counts.get("disk cache hit", 0)
                local = sum(int(r["count"]) for r in runners if r.get("execKind") == "Local")
                total = counts.get("total", actions.get("actionsExecuted", 0))
                ms = metrics.get("timingMetrics", {}).get("wallTimeInMs", "unknown")
                return f"`{path.stem}` recorded {hits} disk cache hits, {local} local, {total} total actions in {ms} ms"
    return f"`{path.stem}` has no build metrics"


def output(name, value):
    with open(os.environ["GITHUB_OUTPUT"], "a") as stream:
        print(f"{name}={value}", file=stream)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("bep").add_argument("file", type=Path)
    for command in ("space", "restore", "pack"):
        sub = commands.add_parser(command)
        sub.add_argument("layer", choices=SPACE_GIB if command == "space" else ("vendor", "core"))
        if command == "restore":
            sub.add_argument("matched_key")
        if command != "space":
            sub.add_argument("prefix")
        if command == "pack":
            sub.add_argument("source_id", nargs="?")
    args = parser.parse_args()
    base = Path.home() / ".cache/brpc-ci/bazel"
    if args.command == "bep":
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as stream:
            print(bep_summary(args.file), file=stream)
    elif args.command == "space":
        ready = available(base, args.layer)
        if not ready:
            print(f"::notice::Skipping {args.layer} due to low disk space")
        output("available", str(ready).lower())
    elif args.command == "pack":
        key = pack(base, args.layer, args.prefix, args.source_id)
        output("key", key)
        output("id", key.rsplit("-", 1)[1])
    else:
        try:
            identity = restore(base, args.layer, args.matched_key, args.prefix)
        except (ValueError, OSError, KeyError, TypeError) as error:
            shutil.rmtree(base / args.layer, ignore_errors=True)
            print(f"::warning::Skipping invalid {args.layer} snapshot ({error})")
        else:
            output("id", identity)


if __name__ == "__main__":
    main()
