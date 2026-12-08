# Server Stop/Join + TCP RST stress test

Build manually with `BUILD_UNIT_TESTS=ON`:

```sh
cmake --build build --target brpc_server_stop_rst_stress
./build/test/brpc_server_stop_rst_stress 100 8 32
```

Arguments: rounds, Server count, client threads. Each client connects to a real
loopback listener, waits 50 microseconds, and abortively closes with
`SO_LINGER={1,0}` while the Servers concurrently call `Stop(0)` and `Join()`.
The test exits 1 if a Join remains blocked for five seconds, printing the
Acceptor socket map; it exits 2 on setup failure and 3 on the global watchdog.
Use a separate process: a timed-out Join cannot be safely torn down in-process.

This scheduling-sensitive stress test is excluded from the default build and
CTest. On Linux, `taskset -c 0-3` can increase contention. A pass is not proof
that all interleavings are correct; run the deterministic Socket regression test
for the underlying lifetime invariant as well.
