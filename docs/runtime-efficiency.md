# Runtime efficiency and completion contracts

The October 11, 2026 changes reduce repeated local work, preserve economical
tool history across restart, and stop autonomous recovery that has stopped
producing evidence. They keep the native C++20 executable, five tool schemas,
frozen system prefix, selected models and explicit thinking settings.

## Measured results

Baseline: `55496a9cc1d9c2efe265481f880af7cccc8c26bf`. Both versions ran the same
[benchmark source](../tests/benchmark_runtime.cpp), compiled with GCC 15.2.0
and `-O2`, on the same x86-64 host. Five sequential pairs alternated execution
order and used the same CPU affinity. Other host activity was not isolated.
Times below are medians; all samples and successful workflow fixtures are in
[the raw report](benchmark-data/runtime-efficiency.json).

| Fixture | Before | After |
| --- | ---: | ---: |
| Parse one 1 MiB SSE event in 31-byte fragments | 274.918 ms | 6.398 ms |
| 2,000 context-counter reads, 96 messages and 384 KiB opaque replay | 3,861.734 ms | 0.040 ms |
| Serialized request after resuming eight repeated large reads | 102,567 bytes | 19,407 bytes |
| Estimated context after that resume | 25,705 tokens | 4,913 tokens |
| Model requests in an alternating-failure loop | 100 | 12 |
| Estimated input across that failure loop | 421,986 tokens | 20,148 tokens |

The fragmented parser fixture is about 43 times faster. Resume retains the
live request byte-for-byte instead of expanding repeated results; that fixture
uses 81% fewer request bytes. Bounding the failure fixture removes 88% of model
requests and about 95% of estimated input.

These are offline fixtures, not live-provider latency, billed-token savings or
an overall application speedup. Context-counter timing measures repeated reads
of an unchanged history after its initial accounting; appending a message still
counts that message. Token estimates use the native estimator on serialized
OpenAI-compatible requests including the frozen system prefix. Actual model
tokenization and provider caching differ.

The existing simple-edit, steady-progress and repeated-large-result fixtures
still pass with 4, 29 and 9 model requests respectively. The steady-progress
fixture adds seven estimated input tokens for a convergence reminder that is
now a durable message. The other two fixtures' estimated input is unchanged.
Their artificial provider delays do not establish a real latency improvement.

## Runtime changes

- Context estimates count appended messages once. Resume, compaction and image
  eviction invalidate the estimate. Opaque provider replay remains intact.
- The SSE splitter scans new bytes for an event boundary, then parses the
  completed event once. Multiline data, CRLF and arbitrary chunk splits retain
  their existing meaning.
- Session events retain the exact model-visible result when it differs from
  the ordinary capped raw receipt. Repeated-result references survive restart;
  compaction materializes evidence before removing its anchor. Reused call IDs
  cannot make a reference point at different evidence.
- Autonomous work gets one strategy correction after six tool rounds without
  new successful evidence and pauses after twelve. New successful evidence
  renews the consecutive window. Identical-batch, round and goal-cycle limits
  remain in effect.
- Verification and hooks need exit code zero. A useful exploratory no-match
  result cannot certify a change. Required verification, failed hooks and
  rejected or unavailable review cannot become a successful completion just
  because a retry budget ended. A cheap completion prefilter cannot override a
  council rejection.
- Pending goal verification and changed paths survive restart and compaction.
  An unresolved required check prevents the goal auditor from certifying it.
- Throwing stream callbacks reap the owned subprocess, close its descriptors,
  restore the caller's SIGPIPE state and remove private transport staging.

## Compatibility and verification

New session records use optional `wire` and `wire_ref` fields; older logs remain
readable and replay their bounded raw results as before. Raw tool receipts are
still saved. Pending goal paths and verification metadata are validated before
loading or saving.

`Agent::runTurn` now returns `turn incomplete: ...` when required checks remain
unresolved. Print mode therefore exits nonzero while retaining partial work.
The CLI fixture verifies exit code 1, preserved edited contents and a durable
`incomplete` outcome.

The regression suite covers OpenAI, Anthropic and Codex request parity after
resume, evidence retention through compaction, context accounting and image
eviction, stagnation and renewed progress, verification/review across goal
restart, malformed checkpoint metadata, fragmented streams and exception
cleanup. The runtime benchmark checks its correctness contracts and fails if
they regress; CI runs it for GCC and Clang.

Validation commands:

```sh
make -j4 test
make -j4 test CXX=clang++  # in an independent build tree
make -j2 sanitize         # in an independent build tree
make check-workflows
make bench
make bench-runtime
./scripts/test-release.sh
python3 tests/media_integration.py ./pocket --out build/media-verification
```

The browser/media checks exercise rendered pixels, local footage seeking,
required-asset failures, layout findings and H.264/AAC export and decoding.

## Requests, streams and disk writes (December 2026)

Baseline `b4824a7`; GCC 13.3, `-O2`, x86-64, four cores. Medians of nine runs of
each build, taken in turns because the machine itself was not equally fast all
the time.

| What pocket spends on | Before | After |
| --- | ---: | ---: |
| Writing 1 MiB of source text as JSON | 3.6 ms | 1.2 ms |
| Reading it back | 1.7 ms | 1.2 ms |
| One request of 1.9 MB, text only | 26.6 ms | 17.2 ms |
| One request of 7.5 MB, with four images | 78.0 ms | 45.0 ms |
| One reply streamed as 12,000 reasoning deltas | 101.5 ms | 24.2 ms |
| One tool round in a short conversation | 13.9 ms | 12.7 ms |
| One tool round while a conversation grows to 2.4 MB | 72.4 ms | 20.6 ms |

The first two are the `wire_json` fixture of `make bench-runtime`. The others ran
the whole path, curl included, against a server on the same machine that answers
at once. They show what pocket adds to the time a model takes, not how fast a
session gets.

- JSON strings are escaped and parsed in runs between special characters.
- A stream is read as it arrives and not kept; before, all of it was copied
  into a buffer that was only needed when the reply was not a stream after all.
- curl no longer sends `Expect: 100-continue`. Servers that ignore it cost a full
  second on every request over 1 MiB.
- One tool round used to wait for the disk nine times, now four or five times
  (counted with strace: 8.8 and 4.5 on average). The conversation itself is still
  flushed before and after every tool call. Session metadata is only written when
  it changed, learned statistics without a flush.
- The model catalog is parsed once at startup, not once per role.
