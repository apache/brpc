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

"""Plan against repository-wide Actions usage. Delete only listed cache IDs."""

from collections import Counter, deque
from datetime import datetime, timedelta, timezone
import json
import os
import re
import subprocess

from bazel_cache_policy import (
    HEADROOM_MB, LIMIT_MB, MB, NEW_BAZEL, NEW_PROTOBUF, RESIDENT_MB,
    ROTATION_MB, ROUND_MB, planned_keys,
)

MASTER = "refs/heads/master"
PREFIXES = {
    "vendor": ("brpc-ci-v2-bz-v-",),
    "core": ("brpc-ci-v2-bz-c-",),
    "bazelisk": ("brpc-ci-v2-bazelisk-",),
    "repo": ("brpc-ci-v2-repo-",),
    "dep": ("brpc-ci-v2-dep-",),
    "ccache": ("brpc-ci-v2-cc-",),
    "old-disk": ("Linux-bazel-disk-", "macOS-bazel-disk-"),
    "old-repo": ("Linux-bazel-repository-", "macOS-bazel-repository-"),
    "old-ccache": ("Linux-ccache-", "macOS-ccache-"),
}
DEFAULT_GC = {"old-disk", "vendor", "core", "ccache"}
STRICT_GC = DEFAULT_GC | {"old-repo", "repo", "bazelisk"}


def family(key):
    return next((kind for kind, prefixes in PREFIXES.items() if key.startswith(prefixes)), "other")


def slot(key):
    """Group generations of one recipe domain, profile or download set."""
    kind = family(key)
    if kind == "vendor":
        return key.rsplit("-", 2)[0]
    if kind == "core":
        return re.sub(r"-[0-9a-f]{24}-", "-", key.rsplit("-", 1)[0])
    if kind == "repo":
        return key.rsplit("-", 1)[0]
    if kind == "ccache":
        return re.sub(r"-[0-9a-f]{40}$", "", key)
    return key


def unique_entries(entries):
    # Cache accesses can shift the same ID onto another page during pagination.
    return {e["id"]: e for e in entries}.values()


def inventory(entries):
    sizes = Counter()
    for entry in unique_entries(entries):
        sizes[family(entry["key"])] += entry["size_in_bytes"]
    return sizes


def creation_order(entry):
    return entry["created_at"], entry["id"]


def master_caches(entries):
    return {e["key"]: e["size_in_bytes"] for e in sorted(entries, key=creation_order)
            if e["ref"] == MASTER}


def matched_vendor(active, prefix):
    return next((key for key in reversed(active) if key.startswith(prefix)
                 and re.fullmatch("[0-9a-f]{24}", key[len(prefix):])), None)


def active_slot_keys(active, profiles):
    """Follow the restore order on master, including the core's vendor binding."""
    selected = {}
    for k in profiles:
        for key in (k.repo, k.bazelisk):
            if key in active:
                selected[slot(key)] = key
        vendor = matched_vendor(active, k.vendor_prefix)
        if not vendor:
            continue
        selected[slot(vendor)] = vendor
        prefix = k.core_prefix(vendor.rsplit("-", 1)[1])
        core = prefix + k.source
        if core not in active:
            core = next((key for key in reversed(active) if key.startswith(prefix)), None)
        if core:
            selected[slot(core)] = core
    return selected


def collect(entries, now, strict, profiles=()):
    """Keep the current master recipe even after a rollback to an older generation."""
    entries = unique_entries(entries)
    allowed = STRICT_GC if strict else DEFAULT_GC
    selected = active_slot_keys(master_caches(entries), profiles)
    protected = set(selected.values())
    # A rollback can retire a generation newer than the one being restored.
    seen = {(MASTER, group) for group in selected}
    retained, deleted, dry_run = [], [], []
    pressure = []
    for entry in sorted(entries, key=creation_order, reverse=True):
        key = entry["key"]
        kind = family(key)
        group = (entry["ref"], slot(key))
        # PRs restore only the newest ccache generation for each prefix.
        if kind == "ccache" and group in seen:
            if kind in allowed:
                deleted.append(entry["id"])
            else:
                dry_run.append(entry["id"])
                retained.append(entry)
            continue
        # Actions timestamps are UTC and can include sub-microsecond digits.
        idle = now - datetime.fromisoformat(entry["last_accessed_at"][:19]).replace(tzinfo=timezone.utc)
        retired = kind.startswith("old-") or (kind in ("vendor", "core", "repo") and group in seen)
        seen.add(group)
        if entry["ref"] == MASTER and key in protected:
            retained.append(entry)
            continue
        if kind != "other" and idle >= timedelta(days=1 if retired else 7):
            if kind in allowed:
                deleted.append(entry["id"])
                continue
            dry_run.append(entry["id"])
        elif retired and idle >= timedelta(hours=6):
            pressure.append(entry)
        retained.append(entry)

    # Under quota pressure, strict mode can retire older generations early.
    # Never include current PR 1 caches or unrelated namespaces in this tier.
    used = sum(e["size_in_bytes"] for e in retained)
    for entry in sorted(pressure, key=lambda e: e["last_accessed_at"]):
        if used <= RESIDENT_MB * MB:
            break
        if strict and family(entry["key"]) in allowed:
            deleted.append(entry["id"])
            used -= entry["size_in_bytes"]
            retained.remove(entry)
        else:
            dry_run.append(entry["id"])
    return retained, deleted, dry_run


def plan(entries, profiles):
    """Reserve the whole batch before dispatch. Count caches from every ref."""
    entries = unique_entries(entries)
    used = sum(e["size_in_bytes"] for e in entries)
    active = master_caches(entries)
    profiles = tuple(profiles)
    selected = active_slot_keys(active, profiles)
    resident = used
    slots = {}
    for key, size in active.items():
        if family(key) in ("vendor", "core", "repo", "ccache"):
            group = slot(key)
            if selected.get(group, key) != key:
                resident -= size
            else:
                # Without an explicit match, keep the newest generation.
                resident -= slots.get(group, 0)
                slots[group] = size

    downloads, vendors, cores = {}, {}, []
    for k in profiles:
        missing = [kind for kind in ("bazelisk", "repo") if getattr(k, kind) not in active]
        if missing:
            downloads.setdefault(k.repo, (k, "downloads", missing, slot(k.repo) if "repo" in missing else None))
        parent = selected.get(slot(k.vendor_prefix))
        if not parent:
            vendors.setdefault(k.domain, (k, "vendor", ["vendor"], slot(k.vendor_prefix)))
        else:
            core = k.core_prefix(parent.rsplit("-", 1)[1]) + k.source
            if core not in active:
                cores.append((k, "core", ["core"], slot(core)))

    matrix = []
    remaining = ROUND_MB
    # Give profiles without a fallback a turn even if master changes every run.
    cores.sort(key=lambda candidate: candidate[-1] in slots)
    # Rotate across as well as within queues: even a lone failed download
    # can otherwise consume every round's entire budget.
    candidates = deque([*downloads.values(), *vendors.values(), *cores])
    candidates.rotate(-int(os.getenv("GITHUB_RUN_NUMBER", "0")))
    for k, layer, parts, group in candidates:
        budget = sum(LIMIT_MB[name] for name in parts)
        replaced = slots.get(group, 0)
        if (budget > remaining or used - resident + replaced > ROTATION_MB * MB
                or resident + budget * MB - replaced > RESIDENT_MB * MB):
            continue
        matrix.append({
            "profile": k.profile, "layer": layer, "budget": budget,
            "runner": "macos-latest" if k.profile == "macos" else "ubuntu-22.04",
            "bazel": NEW_BAZEL if k.profile == "new-pb" else "",
            "protobuf": NEW_PROTOBUF if k.profile == "new-pb" else "",
            "bazelisk_mb": LIMIT_MB["bazelisk"] if "bazelisk" in parts else 0,
            "repo_mb": LIMIT_MB["repo"] if "repo" in parts else 0,
        })
        remaining -= budget
        used += budget * MB
        resident += budget * MB - replaced
    return matrix


def delete_cache(endpoint, cache_id):
    """Return False if LRU eviction already removed this cache."""
    try:
        subprocess.run(["gh", "api", "--include", "--silent", "--method", "DELETE",
                        f"{endpoint}/{cache_id}"], stdout=subprocess.PIPE, text=True, check=True)
    except subprocess.CalledProcessError as error:
        status = (error.stdout or "").partition("\n")[0].rstrip("\r")
        if error.returncode == 1 and re.fullmatch(
                r"HTTP/\d+(?:\.\d+)?[ \t]+404(?:[ \t].*)?", status):
            return False
        raise
    return True


def main():
    repo = os.environ["GITHUB_REPOSITORY"]
    head = subprocess.check_output(
        ["gh", "api", f"repos/{repo}/git/ref/heads/master", "--jq", ".object.sha"],
        text=True).strip()
    if head != os.environ["GITHUB_SHA"]:
        summary = f"Skipped stale master checkout {os.environ['GITHUB_SHA'][:12]} (HEAD is {head[:12]})."
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as out:
            print(f"### Cache inventory\n\n{summary}", file=out)
        with open(os.environ["GITHUB_OUTPUT"], "a") as out:
            print(f"summary={summary}", file=out)
            print('matrix={"include": []}', file=out)
            print("warmup=false", file=out)
        return

    endpoint = f"repos/{repo}/actions/caches"
    response = subprocess.check_output(
        ["gh", "api", "--paginate", endpoint + "?per_page=100",
         "--jq", ".actions_caches[] | @json"], text=True)
    entries = [json.loads(line) for line in response.splitlines()]
    strict = os.getenv("STRICT_GC") == "true"
    profiles = list(planned_keys())
    retained, pending, dry = collect(entries, datetime.now(timezone.utc), strict, profiles)
    removed, not_found = [], []
    for cache_id in pending:
        if delete_cache(endpoint, cache_id):
            removed.append(cache_id)
        else:
            not_found.append(cache_id)
    matrix = plan(retained, profiles)

    sizes = inventory(entries)
    total = RESIDENT_MB + ROTATION_MB + HEADROOM_MB
    summary = (f"{sum(sizes.values()) / MB:.1f} of {total} MB used before GC. "
               f"{RESIDENT_MB} MB resident, {ROTATION_MB} MB rotation, {HEADROOM_MB} MB headroom. "
               f"Removed {len(removed)}, not found (404) {len(not_found)}, dry-run {len(dry)}. "
               f"Reserved {sum(row['budget'] for row in matrix)} MB for {len(matrix)} jobs.")
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as out:
        print(f"### Cache inventory\n\n{summary}\n\nFamily | MB\n---|---:", file=out)
        for kind, size in sorted(sizes.items()):
            print(f"{kind} | {size / MB:.1f}", file=out)
        print(f"\nRemoved IDs {removed}\n\nNot found (404) IDs {not_found}\n\nDry-run IDs {dry}",
              file=out)
    with open(os.environ["GITHUB_OUTPUT"], "a") as out:
        print(f"summary={summary}", file=out)
        print("matrix=" + json.dumps({"include": matrix}), file=out)
        print(f"warmup={str(bool(matrix)).lower()}", file=out)


if __name__ == "__main__":
    main()
