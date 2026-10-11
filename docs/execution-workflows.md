# Native execution and reusable workflows

Pocket Harness retains one C++ loop and five tools. It has no YunusPi runtime,
plugin layer, todo service or agent framework. Native task policy and existing
Linux recursion provide the equivalents that fit this architecture.

`thinking: adaptive` allocates low effort to a simple task, medium to uncertain
work, and high to broad or consequential work. Tool observations reassess that
choice: actual process/tool failures raise effort; edits return work to the main model; growing
changes use broader review; healthy discovery avoids periodic local observer
calls. Simple safe work may use the configured `fast` role when the model was
chosen implicitly. Explicit `-m`, `/model`, `/thinking` and resumed session
choices stay authoritative. Images require the main model. A fast-role failure
returns to main; main-provider failure retains the existing fallback policy.
The fast role for execution and advisory planning must also pass the native health/latency history gate: observed
unreliable or substantially slower routing stays on main. Trivial direct answers
skip completion judgments; an implementation request without workspace work
still receives a completion check.

The original request establishes the risk floor. Successful read subtasks use
low reasoning; implementation uses medium; observed failures use high.
Configured reviewer rosters supply one reviewer for small changes and up to
three for complex/risky work. An objection requires a correction or an
evidence-backed response and a follow-up approving verdict, within two council
passes. A cheap prefilter cannot override a council rejection. Edits invalidate
review and lint state. Unchanged work reuses passed
stop hooks. Local observers address repeated failure or stalled progress with
bounded calls; Jev/Span retain ambiguity, output-quality and goal-audit duties.
Goals still need deliverables, passing completion hooks and audit evidence.
Only an actual exit code 0 can satisfy verification or a hook; the ordinary
bash tool may still report a silent search/test exit 1 as a useful no-match
result. Unresolved required checks return an incomplete error and a nonzero
print-mode exit. Goal checkpoints retain outstanding verification and changed
paths through restart and compaction, so an audit cannot erase those obligations.

An autonomous loop without new successful evidence receives one strategy
correction after six tool rounds and pauses after twelve. This catches
alternating failures as well as exact repeated batches. Successful new evidence
renews the consecutive window; ordinary round/cycle budgets remain in force.

Native essentials from YunusPi also include durable `/reminder` schedules and
task-selective project knowledge in `.pocket/memory.md`/`.pocket/notes/*.md`.
They append bounded evidence/instructions to history, preserve the frozen prefix
and explicit model/thinking settings, and perform no helper inference. Reminder
timers are checked only during active work; project notes are editable files,
with current human directions taking priority over historical content.

Generated plans are advisory. Explicit human requirements and return/edge-case
behavior remain authoritative during execution, council review and goal audit.
A generated acceptance suggestion cannot replace a user requirement; optional
choices must be labelled as choices.

Independent specialists can use the existing recursive `pocket -p` path and
Linux background jobs. The workflow contract requires one writer per overlapping
file and allows concurrency only when independent work saves more time than
handoff/context costs. A subtask or todo reuses completed discovery, checks and
artifacts; changed dependencies invalidate the affected evidence. This is
execution guidance in the specialist workflows, rather than a new todo database
or an automatic swarm launcher. Actual tool mutations remain ordered.

## Inspect selection without a model call

```sh
pocket --workflow 'Fix the title in README.md'
pocket --workflow 'Build a PHP 8 website and deploy through Git/SSH to Namecheap'
pocket --workflow 'Fine-tune a language model with QLoRA in Google Colab'
pocket --workflow 'Edit sound and mix music with a video animation'
```

This prints JSON with the native complexity, adaptive reasoning, planning and
reviewer budget, UI/video flags and available guides. It does not create a
session, call a provider or prove the workflow has executed.

Explicit skill names and deterministic task domains precede bounded root
manifest evidence. Recommendations only name installed skills and skip guides
already loaded in that session, including restored sessions. Project skills
continue to override bundled/global skills. Jev evaluates ambiguous substantial
requests in one batch. UI and video mutation gates still require their doctrines.

The bundled `project-workflows` guide defines discovery, implementation,
validation and delivery with per-stack recipes. Specialist guides cover PHP 8+,
Node.js, vanilla JS, React CDN/Node, Go, Rust, Java, Python/Flask, Bash, C/C++,
Linux desktop applications, local webapps, algorithms/ML and local/Colab training.
Hosting guidance discovers actual Namecheap/GoDaddy Git/SSH and GitHub integration
before using it; provider names do not establish account capabilities. No hosting
account or training job was created by this release.

Design review preserves existing identity. Generic gradient/card heroes,
cream-and-cursive layouts, fake content and SaaS section templates are concrete
cues to inspect, rather than a ban on intentional colors, fonts or components.
Verify rendering and interaction after meaningful changes; repeat review only
when the artifact changes or evidence remains unresolved.

## Build, package and release

```sh
make -j4 test
make check-workflows
make bench
make bench-runtime
./scripts/test-release.sh
# After updating kVersion and CHANGELOG and committing verified changes:
git tag -a vVERSION -m 'Pocket Harness VERSION'
git push origin main vVERSION
```

The release workflow runs the reusable GCC, Clang and sanitizer jobs before
building and publishing a version-matched binary/skills archive plus SHA256.
The release archive supports the Linux architecture named in its filename;
source builds remain the portable path to other Linux systems. Binary and source
installation share a staged installer, replace bundled program data and preserve
personal skills, configuration and sessions. Verify the checksum before unpacking,
then run the archive's `install.sh`; `PREFIX` selects the binary directory while
bundled data follows Pocket's established home data root.

The version, installed routing, a real media command and binary checksum establish
that a local installation contains the released changes. A version string alone
is insufficient. See the benchmark report for measured scope and limitations.

## Second-round precision and diagnostics

Exact large tool output is reused before relevance judgment only while its
referenced result remains in the current context. Each tool still executes;
this is context reuse, not cached execution. Different raw output that happens
to share a truncated excerpt remains a new observation. Compaction preserves
applicable loaded-guide requirements and may reload details when needed.

No-op mutations preserve verification/review state. A new native finding on a
later edit is reported once; material artifact revisions receive at most two
batched semantic checks per file per turn (continuing goals retain their budget). The judge sees task intent, the
changed region and limited reference context. Detected credentials are withheld
from these tool-side assessments. Unknown probabilities never certify quality.
Fonts and palette choices alone do not count as slop; native template cues need
supporting generic content, while Jev can assess the actual task and identity.

`kit reach` and `kit wait` have bounded resolution/connect deadlines. `kit sys`
provides Linux process/resource evidence without environment or command-line
secrets. `kit seo` reports source indexability, metadata and accessibility defects
separately from optional editorial suggestions. `kit asset inspect` preflights
local glTF/GLB files without a network request or loading the binary geometry.

For motion scenes, embedded video follows absolute scene time. Use
`data-render-start` for clip placement, `data-render-offset` for source offset,
and `loop` for explicit looping. Mark an intentionally unavailable decorative
image `data-render-optional`; otherwise failed required images stop export.
Autonomous work stays within configured authority and resource bounds. Blocked
destructive actions return a recovery instruction; they do not grant permission
or weaken the filesystem/network sandbox.

New sessions use the compact base prompt. Resumed sessions retain their frozen
prompt and cache identity; the release does not rewrite their saved history.
Explicit `kit quality --semantic` requires judge credentials in the calling
process. Provider credentials are not implicitly passed to model shell commands.
