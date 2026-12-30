<!--
SPDX-License-Identifier: Apache-2.0

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    https://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Agent Guide for Apache bRPC

Consult these canonical repository documents before making changes or opening
pull requests:

- [CONTRIBUTING.md](CONTRIBUTING.md): coding style, code placement, PR scope
  and splitting, commit expectations, and `status/*` review workflow labels.
- [SECURITY.md](SECURITY.md) and [THREAT_MODEL.md](THREAT_MODEL.md): security
  reporting process and in-scope / out-of-scope threats (consult before
  reporting vulnerabilities).
- [.github/pull_request_template.md](.github/pull_request_template.md): PR
  description template.
- [.github/skills/pr-workflow/SKILL.md](.github/skills/pr-workflow/SKILL.md):
  detailed PR review-label handoff rules.

## Build & Test Invariants

- **Three build systems:** `Makefile` / `config_brpc.sh`, `CMakeLists.txt`, and
  `BUILD.bazel` (plus their `test/` counterparts) are all tested in CI across
  Linux (GCC/Clang) and macOS. When adding, renaming, or removing source or test
  files, update every affected build definition.
- **Language baseline:** C++14 minimum (`WITH_FLATBUFFERS` requires C++17).
- **License headers:** New source, build, and script files must include the
  Apache-2.0 license header checked by `.github/workflows/license-eyes.yml`
  (see `.licenserc.yaml`).
- **Build entry points:** Check `.github/workflows/ci-linux.yml` and
  `.github/workflows/ci-macos.yml` for platform-specific dependencies and flags.
  - Make: run `config_brpc.sh` before `make` or `make -C test` (macOS requires
    GNU `getopt` in `PATH`).
  - CMake: pass `-DBUILD_UNIT_TESTS=ON` for tests, and `-DDOWNLOAD_GTEST=OFF`
    in offline environments when system GoogleTest is installed.
  - Bazel: `bazel build //:brpc` and `bazel test //test:<target>` (or
    `//test/...`).

## Testing Notes

- Unit tests use Google Test under `test/`. `bvar_*_unittest.cpp`,
  `bthread_*_unittest.cpp` (and `bthread_unittest.cpp`), and
  `brpc_*_unittest.cpp` are discovered by glob; `butil` tests are listed
  explicitly (`TEST_BUTIL_SOURCES`) in `test/Makefile`, `test/CMakeLists.txt`,
  and `test/BUILD.bazel`. Prefer `*_unittest.cpp` with an Apache-2.0 header for
  new tests (`test/*.cc` is excluded in `.licenserc.yaml` for legacy
  Chromium-derived tests).
- Run the smallest relevant test target first (for example,
  `./<test_bin> --gtest_filter=...`,
  `ctest --test-dir build --output-on-failure -R <regex>`, or
  `bazel test //test:<target>`), then broaden as needed.
- Some integration tests require `redis-server` or `mysql` and may skip when
  absent; RDMA hardware tests require an RDMA-capable host.
