// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.

// Date: 2015/08/27 17:12:38

#include <atomic>
#include <cstdlib>
#include <unistd.h>
#include "butil/file_util.h"
#include "butil/files/scoped_temp_dir.h"
#include "butil/thread_local.h"
#include "bvar/passive_status.h"
#include "bvar/reducer.h"
#include <gtest/gtest.h>
#include <gflags/gflags.h>

#ifdef UNIT_TEST
namespace bvar {
bool dumping_thread_stop_requested_for_test();
bool dumping_thread_waiting_for_test();
}
#endif

namespace {

std::atomic<bool> dump_entered{false};
std::atomic<bool> release_dump{false};
std::atomic<bool> dumper_exited{false};

void block_dump(std::ostream& os, void*) {
    if (butil::thread_atexit([] { dumper_exited = true; }) != 0) {
        std::_Exit(1);
    }
    dump_entered = true;
    while (!release_dump) {
#ifdef UNIT_TEST
        // In the active case, stay in the callback until shutdown has sent
        // its signal. The dumper must then skip the timed wait.
        if (bvar::dumping_thread_stop_requested_for_test()) {
            break;
        }
#endif
        usleep(1000);
    }
    os << 1;
}

void check_dumper_shutdown(void (*before_exit)() = nullptr) {
    // Re-exec with a fresh dumping_thread_once even if another test enabled it.
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
#endif
    ASSERT_EXIT({
        alarm(15);
        // Keep the directory alive through the exit handlers below.
        static butil::ScopedTempDir dir;
        if (!dir.CreateUniqueTempDir()) {
            std::_Exit(5);
        }
        static const auto file = dir.path().Append("probe.data");
        bvar::PassiveStatus<std::string> status("shutdown_probe", block_dump, nullptr);
        // Register first so this runs after the dumper's exit handler.
        if (std::atexit([] {
                if (!dumper_exited) {
                    const char msg[] = "Dumper still running at teardown\n";
                    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
                    std::_Exit(2);
                }
                std::string contents;
                if (!butil::ReadFileToString(file, &contents) ||
                    contents.find("shutdown_probe") == std::string::npos) {
                    std::_Exit(6);
                }
            }) != 0) {
            std::_Exit(3);
        }
        GFLAGS_NAMESPACE::SetCommandLineOption("bvar_dump_file", file.value().c_str());
        GFLAGS_NAMESPACE::SetCommandLineOption("bvar_dump_include", "shutdown_probe");
        GFLAGS_NAMESPACE::SetCommandLineOption("bvar_dump_interval", "60");
        GFLAGS_NAMESPACE::SetCommandLineOption("bvar_dump", "true");
        while (!dump_entered) {
            usleep(1000);
        }
        if (before_exit) {
            before_exit();
        }
        std::exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

#ifdef UNIT_TEST
TEST(FileDumperDeathTest, joins_active_dumper_before_flag_teardown) {
    check_dumper_shutdown();
}

TEST(FileDumperDeathTest, wakes_sleeping_dumper_on_exit) {
    check_dumper_shutdown([] {
        release_dump = true;
        // No more flag changes. Shutdown must interrupt the 60s wait
        // before the 15s alarm fires.
        while (!bvar::dumping_thread_waiting_for_test()) {
            usleep(1000);
        }
    });
}
#else
TEST(FileDumperDeathTest, joins_dumper_before_flag_teardown) {
    // Without the test hooks, only check that the dumper exits and flushes.
    check_dumper_shutdown([] { release_dump = true; });
}
#endif

}  // namespace

class FileDumperTest : public testing::Test {
protected:
    void SetUp() {}
    void TearDown() {}
};

TEST_F(FileDumperTest, filters) {
    bvar::Adder<int> a1("a_latency");
    bvar::Adder<int> a2("a_qps");
    bvar::Adder<int> a3("a_error");
    bvar::Adder<int> a4("process_*");
    bvar::Adder<int> a5("default");
    GFLAGS_NAMESPACE::SetCommandLineOption("bvar_dump_interval", "1");
    GFLAGS_NAMESPACE::SetCommandLineOption("bvar_dump", "true");
    sleep(2);
}
