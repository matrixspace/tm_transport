# RabbitMQ regression runner

Local broker: AMQP 127.0.0.1:5672; management HTTP 127.0.0.1:15672; AMQP uses guest/guest.
Management credentials can be supplied independently through
`RABBITMQ_MANAGEMENT_USER` and `RABBITMQ_MANAGEMENT_PASSWORD` (default guest/guest).
Keep account values in the local environment, outside the repository.
The runner requires management API access and never stops the broker. It only deletes
its own uniquely named RPC queue. The test exchange is the built-in amq.topic.

Build the Meson `test/rabbitmq_test/rabbitmq_test` target with the workspace build
environment loaded and `ninja -j4`. Run:

```
python3 test/rabbitmq_test/run_tests.py builddir_release/test/rabbitmq_test/rabbitmq_test
python3 test/rabbitmq_test/run_tests.py builddir_release/test/rabbitmq_test/rabbitmq_test --stress
```

The stress mode repeats the direct API test for approximately 20 minutes (10,000
broadcasts and RPCs per iteration); it is an initial smoke workload, **not** the
planned payload/concurrency/resource/latency matrix. Upper-layer graph integration,
fault injection, broker unacked assertions, sanitizers and the full matrix remain
required before acceptance. A network-denied preflight returns blocked, not passed.

## Full pressure suite

Build `test/rabbitmq_test/rabbitmq_bench`, then run with the management account in
the environment:

```
python3 test/rabbitmq_test/run_bench.py builddir_release/test/rabbitmq_test/rabbitmq_bench --output /tmp/rabbitmq-pressure.json
```

The default suite runs approximately 20 minutes: warmups; 12 payload/concurrency
configurations (64B/1KiB/64KiB, single and multiple producers/receivers); six rate
steps (1k/s, 10k/s and unpaced); simultaneous broadcast and RPC processes for ten
minutes. Each worker drains for up to 15 seconds, then holds connections open for
six seconds (15 for the mixed soak) so management statistics can settle. `--quick` validates the runner,
not the pressure suite.

Publishers check only the local publish return status, without broker confirms
or mandatory-return detection. Backpressure limits aggregate in-flight
messages to 1 or 64. The rate is a target, not guaranteed throughput. Each process
contains both sending and receiving components; the soak runs independent pub/sub
and RPC processes concurrently. RPC's 16 logical clients share one reply queue
and connection, matching RabbitMQComponent's locator multiplexing. Sequence and
binary payload validation apply to every message. Broadcast counts deliveries to
each subscriber; throughput counts input messages. RPC latency is request/reply
round-trip; broadcast latency ends at subscriber callback. Latencies sample every
64th delivery, retaining at most 65,536 recent samples, and include generation,
publisher lock queueing and payload validation costs. They are sampled quantiles,
not per-message exact quantiles or distributed-clock measurements.

The runner samples worker and broker /proc CPU, RSS, FD and thread counts every
two seconds, scopes channel unacked counters via the worker's socket peer ports,
records the final observed unacked count, and checks that all observed anonymous
queues disappear after process exit. It deletes only its unique named RPC queues.
Broker CPU/resources include any unrelated local traffic and must be interpreted
accordingly. Results are checkpointed after every configuration. No fixed
throughput SLA is assumed. Passing requires complete delivery, correct payloads,
no duplicate/gapped sequences, drained unacked and no observed queue leaks.

If the execution environment hides the host broker's /proc, the runner falls back
to management /api/nodes for broker memory, FD, sockets and Erlang-process counts;
broker CPU is then unavailable. The first full run used a separate management
sampler during the later soak stage; its JSON is attached separately, so it does
not establish a broker resource baseline for the matrix or the entire soak.

## Code layout

- `RabbitMQBench.cpp`: `BenchmarkConfig` parses worker parameters; payload helpers
  construct/validate messages; `LatencySamples` owns bounded samples; `main`
  connects components, controls producers and emits the unchanged JSON result.
- `run_bench.py`: `ManagementClient` handles HTTP; `workload_groups` defines the
  matrix; `BenchmarkSuite` starts workers, samples owned resources, evaluates
  cleanup and checkpoints results. Importing it does not start a test.
- `run_tests.py`: reuses management authentication for direct API smoke tests.
- `summarize_bench.py`: independently renders configuration, integrity and soak
  resource sections; it does not connect to the broker.

Historical reports in doc/20261214-rabbitmq-reliability/pressure/ and
pressure-refactored/ used confirms. pressure-ten-minute/ used local send checks
with the old fixed one-second TTL. Those are historical measurements, not full
pressure validation of the current default with no publisher-imposed TTL.

## Local publish failure regression

On Linux build `test/rabbitmq_test/rabbitmq_publish_failure_test`, then run with
management credentials in the environment:

```
python3 test/rabbitmq_test/run_tests.py builddir_release/test/rabbitmq_test/rabbitmq_publish_failure_test --publish-failure
```

The linker wrapper injects a socket-error return for one calling-thread publish,
then uses the real local broker for subsequent sends. It checks all four exception
policies for broadcast, RPC request and RPC final reply, including retries after
failure. The runner cleans only the four uniquely named test RPC queues. The
ordinary smoke test also checks that an absent RPC destination is accepted as a
local send; it no longer expects an unroutable-message exception.

To run the same complete 22-configuration matrix in approximately ten minutes,
add `--duration-minutes 10` to the full-suite command. It uses 2-second warmups,
8-second matrix cases, 12-second rate steps and a 240-second mixed soak, retaining
all payloads, concurrency levels, windows, rate targets and acceptance checks.
The default `--duration-minutes 20` keeps the original timings. Both budgets
include fixed drain/settle/cleanup overhead; they are approximate wall times.
`--quick` remains a two-case runner preflight, not the ten-minute suite.

The worker accepts an optional final `settle_seconds` argument (default 6). The
runner uses 15 for mixed soak in both full profiles: a long load can leave cached
management channel counters nonzero beyond the original six-second window.
All queue scopes must still be present when unacked is checked; closing a queue
to get a zero count is never accepted. Actual broker ACK latency and management
cache latency are not distinguished by these samples.

## Broadcast message TTL

The publisher locator accepts `ttl_ms` (milliseconds):

| Value | Behavior |
|---|---|
| omitted or `0` | Do not send the AMQP expiration property (default). |
| `1` through `315360000000` | Send the specified per-message TTL. |
| empty, negative, non-integer, overflow or out of range | Throw a configuration error before creating a publishing connection. |

Examples of high-level transport channels:

```
rabbitmq://127.0.0.1::guest:guest:amq.topic
rabbitmq://127.0.0.1::guest:guest:amq.topic[ttl_ms=60000]
rabbitmq://127.0.0.1::guest:guest:amq.topic[ttl_ms=1000]
```

**Default behavior changed:** broadcasts previously always had a one-second TTL.
The default now avoids publisher-imposed expiration during slow consumption.
Use `ttl_ms=1000` to retain the previous behavior. Set it on the publishing
locator; putting it on a subscription does not change incoming message TTL.
The setting is captured by each publishing function and also works with outbound
hooks. Public function signatures are unchanged. RPC requests retain their
existing 5000ms expiration.

`ttl_ms=0` omits the property; it does not send AMQP expiration `"0"`, which would
request immediate expiry. Broker queue TTL/policies still apply, and a shorter
queue TTL can expire a message even when this setting is disabled. Disabling
expiry does not provide durable/offline subscriptions: queues are still temporary,
and a slow consumer can accumulate messages. The supported positive upper bound
matches [RabbitMQ 3.13's ten-year limit](https://github.com/rabbitmq/rabbitmq-server/blob/v3.13.7/deps/rabbit_common/src/rabbit_misc.erl#L1033-L1040).

Build `test/rabbitmq_test/rabbitmq_ttl_test`, then run with management credentials
in the environment:

```
python3 test/rabbitmq_test/run_tests.py builddir_release/test/rabbitmq_test/rabbitmq_ttl_test --ttl
```

The real broker test binds two queues without consumers and waits until all
messages are ready before delaying consumption by 2.2 seconds. A fast component
subscriber receives the same publications immediately. It checks default/zero
retention, explicit expiry, longer TTL and wire headers, outbound hooks,
normalization, maximum/invalid values, and independent queue-level TTL. It does
not use a slow callback as evidence of waiting in the broker, since messages may
already have been prefetched into the client. All test queues are exclusive and
removed when their connections close.

## Code review regressions

On Linux build `test/rabbitmq_test/rabbitmq_review_test` and run:

```
python3 test/rabbitmq_test/run_tests.py builddir_release/test/rabbitmq_test/rabbitmq_review_test --review
```

The runner uses a unique prefix and cleans the four named RPC queues. Linker
wrappers pause actual deliveries/publications and inject an ACK send failure;
all other operations use the real local guest broker. Cases cover synchronous
subscription/shared-client removal; callback reentry; raw/typed importer stop;
self-removal; shutdown-before-dispatch requeue; no reject after ACK failure;
same-ID reuse on the same reply queue; 24 failed-hook/filtered/failed-callback
routes; and connection reuse across 100 TTL values while preserving vhost.

External removal returns after the removed callback has completed. The final
RPC client also waits for consumer cleanup. Self-removal cannot wait for itself:
the current callback must return before its captured state is destroyed. Importer
control stop now runs synchronously and never holds its own mutex during removal.
Unprocessed shutdown deliveries are rejected with requeue=true. Once hook or
callback processing starts, malformed/filter/exception cases intentionally reject
without requeue to avoid poison-message loops. An ACK send failure closes the
consumer without issuing another reject, including under Ignore policy.

Explicit sanitizer targets (not built by default): `rabbitmq_review_sanitized`,
`rabbitmq_test_sanitized`, `rabbitmq_bench_sanitized`. They share an instrumented
component library with AddressSanitizer and UndefinedBehaviorSanitizer; installed
third-party libraries are unchanged. Use the same runners and --review/--quick
flags as the corresponding ordinary target, with `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1`
and `UBSAN_OPTIONS=halt_on_error=1`.
