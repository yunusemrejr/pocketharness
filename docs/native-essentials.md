# YunusPi abilities in native Pocket Harness

The integration uses the existing C++ loop, five file/shell/skill tools and
Linux processes. It does not load YunusPi's JavaScript runtime. The requested
priority is native essentials.

| YunusPi ability | Pocket Harness implementation |
| --- | --- |
| Standing instructions | `/reminder TEXT`, `/reminder list`, `/reminder clear`; independent five-minute schedules, active-boundary delivery, durable resume and compaction |
| Project knowledge retrieval | `.pocket/memory.md` and `.pocket/notes/*.md`; whole-section BM25 selection, file/line provenance, bounded automatic retrieval and explicit `kit memory QUERY` |
| Code navigation | `kit find`, `kit sym`, `kit refs`; bounded lexical discovery with Git ignores and an unversioned-project fallback |
| Long-task continuity | Existing goal work/audit checkpoints, request anchors, retained recent tool pairs, cancellation and explicit paused-goal resume |
| Evidence and quality | Existing write/edit lint, verification commands, stop/goal hooks, review quorum and incomplete outcomes |
| Efficient assistance | Existing native task policy, role health, exact-result reuse, stable cached prefixes and optional local/remote judges; query-only BM25 counts |
| Independent reasoning | Existing `/double` evidence passes and reconciliation; read-only kernel confinement, budgets and cancellation |
| Coordination/background work | Existing scoped workspace notices and locks, recursive `pocket` processes and Linux jobs, process-group cleanup and child cost receipts |
| Research and artifacts | Existing native kit commands for research, browser capture, deterministic media, audio, SVG, dataset/SEO/network/system diagnostics |

This is a mapping of implemented abilities, not a claim of full YunusPi parity.
There is no AST/LSP server, persistent interactive browser session, vector
database, project graph, email integration, or automatic swarm launcher.
External Chrome/FFmpeg/Piper and provider behavior retain their documented
requirements. Code navigation is lexical evidence; project notes are historical
data and never authorize actions or establish current correctness.

Reminders add no provider requests of their own and never wake idle work.
Project-memory lookup uses no provider. Missing, unrelated or credential-bearing
notes do not add content; incomplete reads have explicit diagnostics. Notes are
never copied into new frozen startup prefixes, and existing sessions preserve
their already-frozen prefixes. Exact retained retrieval is deduplicated; when
compaction evicts it, a later task may retrieve the source again.

Bundled guides include self-contained workflow instructions and available local
links, and avoid commands for unbundled helpers.

## Retrieval measurement

Measured locally on 2026-10-06 with GCC 15.2, C++20 `-O2`, on the same fixed
7,620,083-byte corpus of 4,096 synthetic code chunks and three query terms.
Each implementation ran five samples in a separate process, so peak resident
memory includes the same corpus and does not inherit the other implementation's
allocation peak.

| Implementation | Median scoring time | Peak RSS |
| --- | ---: | ---: |
| Previous corpus-token/vocabulary algorithm | 288.83 ms | 49,664 KiB |
| Query-term counts | 58.28 ms | 15,108 KiB |

This fixture measured **4.96× faster scoring and 69.6% lower peak RSS**.
Every score's round-trip representation hashes to `8aa49dbd0ccdadef` in both
implementations. These are synthetic retrieval measurements, not end-to-end
agent latency, API-token savings or a model-quality benchmark.

In a source checkout, reproduce with `make bench-retrieval` (source:
`tests/benchmark_retrieval.cpp`). Raw results are in
[`native-essentials-retrieval.json`](benchmark-data/native-essentials-retrieval.json).

## Verification

The final source passes all 436 regression tests with GCC 15.2, Clang 21.1.8 and
GCC AddressSanitizer/UndefinedBehaviorSanitizer, with no sanitizer findings.
Tests cover independent reminders, idle behavior, active tool rounds,
cancellation, images, resume/compaction, malformed metadata, memory relevance,
source changes, frozen-prefix stability, symlinks, credential exclusion, unusual
filenames, scan budgets, explicit thinking and output-token ceilings.

Workflow contracts and bundled local links pass. The exact package/install smoke
check passes in an isolated prefix containing spaces, including private config
and personal-skill preservation and refusal of an invalid binary destination.
Real Chrome/FFmpeg integration passes CSS/WAAPI/footage pixel checks, asset
safety, 3D preflight, lint, readability, clip editing, H.264/AAC decoding and
video checks. The existing native-loop benchmark passes its simple edit,
complex task and repeated-result cases.

Agent regression and loop-benchmark requests use injected providers. These
checks establish native behavior and request contracts; they do not establish
live provider quality or provider-reported cache savings.
