# Prompt caching

An agent sends its whole conversation with every request. A provider that still
has the beginning of it cached charges a tenth or less for that part, so in a
long session the hit rate decides most of the bill. The rules pocket follows
are in the [README](../README.md#prompt-caching); this page has the measurement.

## Simulated hit rates

`make bench-cache` runs a scripted model against simulated caches. The model
works through six instructions of nine requests each: six file reads, a write, a
check, an answer. The caches differ in what they can find again:

- **Marked**: only what a `cache_control` marker was set on, up to 20 blocks
  back. That is Claude, directly or through OpenRouter.
- **Filed by reasoning level**: any prefix, but only from requests with the same
  effort. OpenAI documents this.
- **Automatic**: any prefix of 1,024 tokens or more. Most others.

Baseline: `b4824a7`. Both versions ran the
[same source](../tests/benchmark_cache.cpp); all counts are in
[the raw report](benchmark-data/prompt-cache.json).

| Provider | Session | Read from cache before | after | Cost |
| --- | --- | ---: | ---: | ---: |
| Claude through OpenRouter | plain | 0% | 90.0% | −75% |
| | `/double` | 0% | 92.1% | −73% |
| | four compactions | 0% | 84.2% | −65% |
| Claude, Anthropic API | plain | 96.5% | 96.5% | 0% |
| | `/double` | 84.9% | 96.1% | −30% |
| | four compactions | 86.2% | 91.8% | −10% |
| Filed by reasoning level | plain | 89.8% | 89.8% | 0% |
| | `/double` | 90.0% | 91.9% | −6% |
| | four compactions | 78.6% | 83.8% | −13% |
| Automatic | plain | 96.3% | 96.3% | 0% |
| | `/double` | 94.1% | 96.0% | −5% |
| | four compactions | 86.2% | 91.3% | −8% |

Cost uses one set of relative prices for all rows: input 1, cached input 0.1,
storing 1.25 for Claude, output 5, with an assumed 150, 400 or 900 reasoning
tokens per request at low, medium or high effort. OpenAI's models since GPT-5.6
charge for storing too, which these figures leave out.

This shows what the requests make possible. It is not a measurement of any
provider: a real cache expires, is spread over machines and has other prices.
CI fails when a hit rate drops below its floor, so a change that spoils the
prefix does not go unnoticed.

## What changed

- Claude and Qwen through OpenRouter cache nothing unless the request marks it,
  and pocket sent no markers there.
- Besides the end of the conversation, the end of the previous request stays
  marked. The two `/double` streams reason at another level than the main loop,
  and this is where their common part ends, so they share one copy of it. The
  marker also keeps the conversation within reach when a round adds more than 20
  blocks: ten parallel calls with their results, on hosts that count each one.
- The two `/double` streams sent no tool schemas. Schemas come first in a
  prompt, so neither stream could read what the main loop had cached.
- A compaction summary was a separate request that paid full price for an
  excerpt of the conversation. The main model now writes it at the end of the
  cached conversation, unless a `fast` role is assigned.
- Where the cache is filed by reasoning level, adaptive thinking lowers the level
  only when the reasoning it saves is worth reading the conversation again.
- OpenAI's models since GPT-5.6 store every prompt and charge 1.25 times the input
  price for it. Prompts that are sent only once, such as reviews and summaries, now
  ask OpenRouter not to store them.

## Your own sessions

`/session` and the status bar show what the provider reported; `-p` prints it to
stderr. If a long session stays near zero:

- A gateway in front of Claude needs `"prompt_cache": "explicit"` in its provider
  entry, unless it speaks the Anthropic protocol.
- A provider that spreads requests over machines may need a `session_key`.
- After breaks of more than five minutes Claude's cache is gone. With
  `"cache_ttl": "1h"` it outlives them; storing then costs 2 instead of 1.25
  times the input price.
