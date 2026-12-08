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

// Standalone diagnostic: real Servers, real loopback TCP RST, bounded Join.
#include <atomic>
#include <chrono>
#include <cerrno>
#include <functional>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sstream> // Before redefining private below.
#include <thread>
#include <vector>
#include <poll.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <gflags/gflags.h>
// Same private-access convention as the repository's unit tests.
#define private public
#define protected public
#include "brpc/server.h"
#include "brpc/acceptor.h"
#include "brpc/socket.h"
#undef private
#undef protected

using namespace std::chrono;
static std::atomic<unsigned long> connected{0}, resets{0};
static void traffic(int port, std::atomic<bool>& quit) {
    while (!quit.load()) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) continue;
        linger rst{1, 0};
        if (setsockopt(fd, SOL_SOCKET, SO_LINGER, &rst, sizeof(rst))) abort();
        if (fcntl(fd, F_SETFL, O_NONBLOCK)) abort();
        sockaddr_in addr{}; addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); addr.sin_port = htons(port);
        int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        if (rc && errno == EINPROGRESS) {
            pollfd p{fd, POLLOUT, 0};
            if (poll(&p, 1, 20) > 0) {
                int error = 0; socklen_t len = sizeof(error);
                rc = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) ? -1 : error;
            }
        }
        if (!rc) ++connected;
        if (!rc) usleep(50); // Keep the accepted fd briefly before RST.
        close(fd); // Abortive close, not shutdown(): sends TCP RST.
        if (!rc) ++resets;
    }
}
static void dump(brpc::Acceptor* a, int index) {
    if (!a) return;
    std::vector<brpc::SocketId> ids;
    {
        std::lock_guard<butil::Mutex> lock(a->_map_mutex);
        fprintf(stderr, "SERVER=%d acceptor=%p status=%d listen_fd=%d map_size=%zu\n",
                index, a, int(a->_status), a->_listened_fd, a->_socket_map.size());
        for (auto it = a->_socket_map.begin(); it != a->_socket_map.end(); ++it) ids.push_back(it->first);
    }
    for (auto id : ids) {
        brpc::SocketUniquePtr s;
        int rc = brpc::Socket::AddressFailedAsWell(id, &s);
        fprintf(stderr, "  id=%llu address=%d", (unsigned long long)id, rc);
        if (s) fprintf(stderr, " owner=%p expected=%p nref=%d fd=%d OWNER_MISMATCH=%d",
                       s->user(), static_cast<brpc::SocketUser*>(a), s->nref(), s->fd(),
                       s->user() != static_cast<brpc::SocketUser*>(a));
        fprintf(stderr, "\n");
    }
}
int main(int argc, char** argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 100;
    int count = argc > 2 ? atoi(argv[2]) : 8;
    int clients = argc > 3 ? atoi(argv[3]) : 32;
    if (rounds <= 0 || count < 2 || clients < count) return 2;
    GFLAGS_NAMESPACE::SetCommandLineOption("minloglevel", "3");
    std::atomic<bool> finished{false};
    std::thread watchdog([&] {
        const auto end = steady_clock::now() + seconds(rounds * 3 + 30);
        while (!finished && steady_clock::now() < end) std::this_thread::sleep_for(milliseconds(100));
        if (!finished) { fprintf(stderr, "GLOBAL_TIMEOUT\n"); _Exit(3); }
    });
    for (int round = 0; round < rounds; ++round) {
        std::vector<std::unique_ptr<brpc::Server>> servers;
        std::vector<int> ports;
        for (int i = 0; i < count; ++i) {
            servers.emplace_back(new brpc::Server);
            brpc::ServerOptions opt;
            opt.idle_timeout_sec = -1;
            if (servers.back()->Start("127.0.0.1:0", &opt)) { fprintf(stderr,"START_FAILED\n"); _Exit(2); }
            ports.push_back(servers.back()->listen_address().port);
        }
        const auto before = connected.load();
        std::atomic<bool> quit{false}, go{false};
        std::atomic<int> done{0};
        std::vector<std::thread> senders, stoppers;
        for (int i = 0; i < clients; ++i) senders.emplace_back(traffic, ports[i % count], std::ref(quit));
        std::this_thread::sleep_for(milliseconds(100));
        for (int i = 0; i < count; ++i) stoppers.emplace_back([&, i] {
            while (!go) std::this_thread::yield();
            if (servers[i]->Stop(0)) _Exit(2);
            if (servers[i]->Join()) _Exit(2);
            ++done;
        });
        go = true;
        std::this_thread::sleep_for(milliseconds(20));
        quit = true;
        for (auto& t : senders) t.join();
        if (connected.load() == before) { fprintf(stderr, "NO_CONNECTIONS round=%d\n", round); _Exit(2); }
        const auto deadline = steady_clock::now() + seconds(5);
        while (done != count && steady_clock::now() < deadline) std::this_thread::sleep_for(milliseconds(10));
        if (done != count) {
            fprintf(stderr, "JOIN_TIMEOUT round=%d joined=%d/%d connected=%lu resets=%lu\n", round, int(done), count, connected.load(), resets.load());
            for (int i = 0; i < count; ++i) { dump(servers[i]->_am, i); dump(servers[i]->_internal_am, i); }
            fflush(stderr);
            _Exit(1); // Do not deadlock in thread/Server destructors.
        }
        for (auto& t : stoppers) t.join();
        if (round % 10 == 0) fprintf(stderr, "ROUND=%d joined=%d connected=%lu resets=%lu\n", round, count, connected.load(), resets.load());
    }
    finished = true; watchdog.join();
    fprintf(stderr, "PASS rounds=%d servers=%d connected=%lu resets=%lu\n", rounds, count, connected.load(), resets.load());
}
