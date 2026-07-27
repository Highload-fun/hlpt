# hlpt - HighLoad Performance Tester

`hlpt` is the load generator used by [highload.fun](https://highload.fun) server
competitions. It replays a fixed list of HTTP requests against a contestant's server
over many keep-alive connections, measures how long the run takes, and validates every
response. The result drives the competition's leaderboard.

**Requests are issued in a randomized order, but they are not all independent: a request
may depend on others, and such a request is held back until every request it depends on
has completed.**

The benchmark is designed so that the **server under test** is the bottleneck, not the
generator. `hlpt` therefore scales its own throughput with the CPU cores it is given.

## Usage

```
hlpt <host> <port> <tasks.json> <result.json.gz>
```

- `host`, `port` - the server to test.
- `tasks.json` - the workload (JSON Lines, one task per line). See [Task format](#task-format).
- `result.json.gz` - gzip-compressed output (JSON Lines). See [Result format](#result-format).

Example:

```
hlpt 127.0.0.1 8080 tasks.json result.json.gz
```

## How it works

1. **Load**: `tasks.json` is parsed in parallel into an in-memory task list. Each task
   carries its request and the expected response (`checks`).
2. **Warm up** (not measured): after loading, the run waits until 5s have elapsed since
   start so the first measurement is not skewed by load time, then opens all 10,000
   keep-alive connections and waits for them. Handshakes go out in parallel and whatever
   fails is retried for up to 5s - a server that is still coming up, or that drains its
   accept queue slowly, is not penalised. The clock starts once the pool is full or the
   window runs out, with no handshake still in flight.
3. **Test** (the timed phase): worker threads drive the connections with an
   edge-triggered `epoll` loop. Each connection sends one request at a time, reads the
   response, and immediately starts its next task. The phase ends when all tasks finish
   or a 60s cap is hit.
4. **Check**: every response is validated against its expected `checks`. The summary and
   per-task results are written to `result.json.gz`.

### The connection pool

The 10,000 connections are a fixed set of *slots*, and holding them for the whole run is
part of what is being measured - the workload is dependency-bound, so most of the pool is
idle most of the time, and cheap idle connections are exactly the property under test.

Once the timed phase starts, every slot that is not carrying a connection is one
`connection_error`: a slot the server never accepted during warm-up, a connection it
closed on its own, one lost mid-response, or one that could not be re-established. Each
is charged once per lost connection, not once per retry, and the slot keeps being
refilled. An explicit `Connection: close` on a response is honoured and costs nothing -
the server pays for it with a fresh handshake instead.

### Task dependencies

Tasks may declare `dependsOn` (a list of task ids). A task only starts once all of its
dependencies have completed. This enforces read-after-write ordering so the workload
exercises the server consistently and so responses can be validated deterministically.

### Throughput and cores

The number of worker threads (and parse threads at load time) equals the number of CPUs
the process is actually allowed to run on, read via `sched_getaffinity` (so it respects a
Docker `--cpuset-cpus`). Throughput scales close to linearly with cores. A single core
handles roughly 100k requests/s on modern hardware; the I/O path is syscall bound, so
extra cores, not micro-optimizations, are what raise the ceiling. Give the generator
enough cores to stay ahead of the server being tested.

## Task format

`tasks.json` is JSON Lines (one object per line):

```json
{
  "id": 1,
  "dependsOn": [],
  "method": "POST",
  "location": "/auth",
  "path": "/auth",
  "query": "",
  "headers": {"X-FORWARDED-FOR": "140.248.59.51"},
  "body": "{\"login\":\"...\",\"password\":\"...\"}",
  "checks": {
    "code": 200,
    "headers": {"Content-Type": "application/json"},
    "jsonBody": {"...": "..."},
    "textBody": ""
  }
}
```

- `location` is the route template used for reporting; `path` (+ optional `query`) is the
  actual request target.
- `checks` is the expected response: status `code`, required response `headers`, and
  either `jsonBody` (compared structurally) or `textBody` (compared exactly). Omitted
  fields are not checked.

### Generating task files

You can hand-write `tasks.json`, but for realistic workloads use the companion Go
library [go-hlpt-generator](https://github.com/Highload-fun/go-hlpt-generator). It
produces this exact JSON Lines format from a set of weighted "jobs" and computes the
`dependsOn` edges for you, so a randomized workload stays deterministically checkable
(read-after-write ordering, etc.).

```
go get github.com/Highload-fun/go-hlpt-generator
```

## Result format

`result.json.gz` is gzip-compressed JSON Lines.

First line - run summary:

```json
{"_summary_": true, "connections": 10000, "connection_errors": 0, "connections_duration": 411488882, "test_duration": 20170000000}
```

- `connections` is how many connections were successfully established, counting the
  refills that follow a `Connection: close` - so a healthy run reports at least 10,000.
- `connection_errors` is how many connections the server would not accept or did not
  hold. See [The connection pool](#the-connection-pool).
- `connections_duration` is how long warm-up took to fill the pool. It is reported for
  diagnostics and is *not* part of `test_duration`, which covers the timed phase only.

Both durations are in nanoseconds.

One line per task:

```json
{"id": 1, "method": "POST", "location": "/auth", "started": 1782587051334656274, "duration": 12345, "ok": true, "error": ""}
```

- `duration` is the request's wall-clock time in nanoseconds (0 if it never finished, e.g.
  the 60s cap was hit before it ran).
- `ok` is whether the response matched `checks`; `error` describes the first mismatch.

Throughput is derived downstream as `completed_tasks / test_duration`, where a completed
task is one with a non-zero `duration`.

## Build

The bundled `third_party/zstr` is a git submodule, so clone recursively:

```
git clone --recursive <repo-url>
# or, in an existing clone:
git submodule update --init
```

### Docker (static binary, used in production)

```
docker build -t hlpt .
```

Produces a `FROM scratch` image containing a statically linked `/bin/hlpt`. The default
command targets a server reachable as `solution_test:8080`, reads `/data/tasks.json`, and
writes `/result/result.json.gz`.

### Local

Requires `cmake`, a C++20 compiler, `nlohmann-json3-dev`, and `zlib1g-dev`.

```
cmake -DCMAKE_BUILD_TYPE=Release .
make -j
```

## Source layout

| File | Responsibility |
|------|----------------|
| `main.cpp` | Entry point: load, warm up, spawn timeout/connect/worker threads, run, validate, write results. |
| `TasksManager.*` | Parses `tasks.json`, owns the dependency-ordered ready stack (`NextTask`/`FinishTask`), tracks completion. |
| `Tester.*` | Owns the `epoll` instance and the connection pool (warm-up, refills, connection errors), runs the event loop, hands ready tasks to idle connections. |
| `Connection.*` | Per-connection state machine: complete the handshake, send request, read response, parse HTTP, finish the task. |
| `Task.h` | A single request: method/path/headers/body, expected `checks`, response buffer, timing, and `Check()`. |
| `cpuutil.h` | `assignedCpuCount()` - the cpuset-aware core count used to size the thread pools. |
| `strutils.h`, `HttpResponse.h`, `Defer.h` | HTTP/string helpers and a scope-guard utility. |
| `test/` | Regression tests: a toy server that can dodge or break the generator on demand, plus the cases that pin the behaviour down. |

## Tests

```
cmake -DCMAKE_BUILD_TYPE=Release . && make -j
test/run.sh
```

Each case starts `test/testserver.cpp` with a flag reproducing one way a server can dodge
or break the load generator - a tiny accept backlog, a late `listen()`, accepting only a
handful of connections, shedding the pool mid-run, `Connection: close` - and asserts what
the summary must say. The suite runs a 2,000-connection pool by default so a full pass
does not leave the ephemeral port range in `TIME_WAIT`; `HLPT_TEST_POOL=10000 test/run.sh`
runs it at production size.

The sizes and timings are read from the environment so the tests can drive a whole run in
a second. Production sets none of them and gets the defaults: `HLPT_CONNECTIONS` (10000),
`HLPT_TIME_BEFORE_START_US` (5s), `HLPT_WARMUP_US` (5s), `HLPT_MAX_TEST_US` (60s).

## License

hlpt is free software, licensed under the GNU General Public License version 3. See
[LICENSE](LICENSE) for the full text.

Third-party components retain their own licenses; see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
