// PocketHarness - native intelligence. Small deterministic algorithms in
// place of heavyweight ML subsystems: fuzzy search, BM25 ranking, a naive
// Bayes stop classifier, and learned provider state (quirks + EWMA health).
// No models, no dependencies, microseconds per call.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace pocket {

// Lowercase alphanumeric words ("gpt-4o mini" -> gpt, 4o, mini).
std::vector<std::string> words(std::string_view s);

// Fuzzy score in [0,1]: exact substring > word-prefix subsequence > loose
// subsequence, blended with trigram overlap for typos. 0 = no match.
double fuzzyScore(std::string_view query, std::string_view text);

// Indices of labels ordered by fuzzyScore (best first); scores below
// minScore are dropped. Empty query keeps every label in order.
std::vector<size_t> fuzzyRank(const std::vector<std::string>& labels, std::string_view query,
                              double minScore = 0.35);

// Okapi BM25 (k1=1.2, b=0.75) of query against each doc; parallel to docs.
std::vector<double> bm25(const std::vector<std::string>& docs, std::string_view query);

// How a model ended its turn when it made no tool call. Multinomial naive
// Bayes over uni+bigrams of the message tail, trained on a built-in seed set.
enum class StopKind { Done, Announce, Permission };
struct StopGuess {
    StopKind kind = StopKind::Done;
    double p = 1;  // posterior of `kind`
};
StopGuess classifyStop(std::string_view finalText);
const char* stopKindName(StopKind k);

// Native execution policy: no network, no learned completion verdict. The
// request establishes a floor; observed failures and growing work escalate
// independently. Explicit model/thinking settings remain Agent's authority.
enum class TaskScale { Simple, Standard, Complex, Critical };
struct TaskObservation {
    int failures = 0;
    int changedFiles = 0;
    int toolRounds = 0;
    int stalledRounds = 0;
    TaskScale actionScale = TaskScale::Simple;
};
struct TaskPolicy {
    TaskScale scale = TaskScale::Simple;
    std::string thinking = "low";
    bool planningBrief = false;
    bool fastModel = true;
    bool workspaceWork = false;  // a text-only answer cannot complete this intent
    int reviewers = 1;
};
TaskPolicy taskPolicy(std::string_view request, const TaskObservation& observed = {});
const char* taskScaleName(TaskScale scale);

// Learned state, persisted in stateDir()/brain.json (small, atomic writes).
// quirks: per "provider:model" wire incompatibilities discovered from 400s
//   (no_reasoning, no_stream_usage, max_tokens, max_output=N, ...).
// health: per route (provider:model[@routing]) EWMA of request success and
//   latency, so two models behind one gateway are judged separately. Entries
//   not refreshed for a week are treated as unknown (stale health expires).
std::vector<std::string> brainQuirks(const std::string& modelKey);
void brainNoteQuirk(const std::string& modelKey, const std::string& quirk);
// Health key for one route: provider, wire model and explicit routing.
std::string brainRouteKey(const std::string& provider, const std::string& model, const std::string& routing = "");
void brainNoteHealth(const std::string& routeKey, bool ok, long ms);
double brainHealth(const std::string& routeKey);  // EWMA success, 1 when unknown
// Advisory implicit routing only. A single snapshot compares sufficiently
// observed health/latency per route; unknown or stale routes remain eligible,
// and an identical route is trivially "fast". Never used to override a user's
// explicit model selection.
bool brainPreferFast(const std::string& mainRoute, const std::string& fastRoute);
std::string brainStatus();                        // human summary, one line per provider

// What a rejected request carried, as far as a 400 could be about it.
struct SentFeatures {
    std::string tokenParameter = "max_tokens";
    long maxTokens = 0;      // its value
    std::string effort{};    // reasoning level on the wire ("" = none sent)
    std::string efforts{};   // the levels it was known to take ("" = nothing known)
    std::string thinking{};  // thinking.type on the wire ("adaptive", "enabled", ...)
    bool display = false;    // thinking.display
    bool reasoning = false;  // any reasoning knob at all
    bool replay = false;     // reasoning kept from earlier turns
    bool cacheMarks = false, cacheTtl = false;
};
// Map a provider 400 body to a quirk to learn ("" = nothing recognizable).
// The "..._once" answers change only the retry and are never stored.
std::string quirkFromError(const std::string& err, const SentFeatures& sent);

}  // namespace pocket
