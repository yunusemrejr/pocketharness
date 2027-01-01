// PocketHarness - provider client: wire protocols, not brands.
// HTTPS is delegated to the system `curl` binary (argv-based, streamed).
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include "common.h"
#include "config.h"
#include "json.h"

namespace pocket {

struct ToolCall {
    std::string id;
    std::string name;
    std::string argsJson;  // raw JSON object string (may be "")
    // Set when the model sent unusable arguments: the call is answered with
    // this error instead of running, so one malformed call never ends a turn.
    std::string invalid{};
    // Opaque provider data that must come back with the call (Gemini signs its
    // thoughts here). Moved into the message's replay with the final call ids.
    json::Value extra{};
};

struct ToolDef {
    std::string name;
    std::string description;
    std::string paramsJson;  // JSON Schema object (serialized)
};

// One vision payload: raw bytes are base64'd once at attach time and the
// data URL is rebuilt byte-identically on every request (cache-stable).
struct ChatImage {
    std::string mime;  // image/png|image/jpeg|image/gif|image/webp
    std::string b64;   // base64-encoded file bytes
};

struct ChatMessage {
    std::string role;  // user|assistant|tool
    std::string content;
    std::vector<ToolCall> toolCalls;  // assistant messages only
    std::string toolCallId;           // tool messages only
    std::vector<ChatImage> images{};  // user messages only (empty by default)
    json::Value replay{};  // signed/opaque reasoning, scoped to the originating model
    std::string toolResultRef{};  // internal deduplication anchor; never sent as provider metadata
};

struct ChatRequest {
    ResolvedModel model;
    std::string system;
    std::vector<ChatMessage> messages;
    std::vector<ToolDef> tools;
    std::string thinking = "off";  // auto|off|none|minimal|low|medium|high|xhigh|max
    bool stream = true;
    long maxTokens = 8192;
    // Stable per-PocketHarness-session tag. Sent as OpenRouter `session_id`
    // for sticky routing to the warm-cache endpoint; ignored elsewhere.
    std::string sessionTag;
    // Absolute end-to-end deadline for this logical request (monotonic nowMs;
    // 0 = none). Each transport attempt's timeout is clamped to what remains,
    // and no retry is started whose backoff would cross it.
    int64_t deadlineAtMs = 0;
    // False for a one-off prompt no later request extends (a review, a
    // summary): storing it in the provider's cache would only cost extra.
    bool reusePrefix = true;
    bool dropReplay = false;  // leave stored reasoning out of the history
};

// Token accounting, exactly as the provider reported it (-1 = unreported).
// Never inferred: a miss/expiry is simply what the provider says.
struct Usage {
    long inTokens = -1;    // whole prompt, cached part included
    long outTokens = -1;
    long cacheHit = -1;    // cached/reused input tokens
    long cacheMiss = -1;   // uncached input tokens (DeepSeek prompt_cache_miss)
    long cacheWrite = -1;  // part of the miss stored for later, often at a premium
    double cost = -1;      // reported request cost, if any (OpenRouter)
};

// What the response costs at list prices, in USD; -1 when prices or token
// counts are unknown. Unpublished cache prices are estimated: a quarter of the
// input price for reads, Claude's surcharge for writes (nobody else reports any).
double listCost(const ModelOptions& prices, const Usage& used);

struct ChatResponse : Usage {
    std::string text;
    std::string reasoning;  // model thinking, when the provider streams it
    std::vector<ToolCall> calls;
    std::string servedModel;  // actual model id the provider reports ("" = unreported)
    json::Value replay{};
    std::string error, stopReason;
    std::string stopDetail;     // the provider's explanation of a refusal
    bool replayDropped = false; // sent without the history's stored reasoning: it was rejected
};

struct ChatCallbacks {
    std::function<void(std::string_view token)> onToken;
    std::function<void(std::string_view chunk)> onReasoning;  // thinking preview
    std::function<void(const std::string& note)> onNotice;    // retry cooldowns
    std::atomic<bool>* cancel = nullptr;
    // Exactly once per HTTP attempt, before validation/retry, including failed
    // or cancelled attempts. Only usage fields are populated; -1 is unknown.
    // This includes billed responses rejected for length/invalid tool calls.
    std::function<void(const ChatResponse& usage)> onUsage;
};

// Retry policy (pure, unit-tested). A failed request is retried only while
// the answer has not started (emitted=false): once tokens reached the UI,
// retrying would duplicate visible output. Retried: curl transport failures
// and HTTP 429/5xx. Never retried: HTTP 4xx (the payload is at fault),
// our own timeout, cancellation, and empty/unparseable 200s.
inline constexpr int kChatMaxAttempts = 4;  // 1 initial + 3 retries
bool shouldRetryRequest(int httpCode, bool curlFailed, bool timedOut, bool emitted);
// Gateway/upstream failure wording (OpenRouter "Provider returned error",
// "overloaded", "upstream ...") that is worth another attempt even when the
// HTTP status is 200 (in-stream error) or a gateway-specific code.
bool isTransientProviderMessage(const std::string& msg);
// Sleeps in short slices; false when cancel fired first.
bool sleepCancellable(long ms, std::atomic<bool>* cancel);
// Cooldown before attempt N (N>=1): 1s, 2s, 4s, ... capped at 30s.
long retryDelayMs(int attempt);
long retryAfterMs(const std::string& headers);  // numeric Retry-After, bounded to 60s

// What a Claude model id says about its request surface. Thinking changed shape
// twice (token budgets, then effort, then always on), and each change made the
// previous form an HTTP 400. The version is read from the id, so a new model
// behaves like its generation without being listed anywhere. An id without a
// readable version (".../claude-opus-latest") counts as the newest.
struct ClaudeTraits {
    bool claude = false;
    bool effort = false;         // 4.6+: adaptive thinking; budget_tokens is on its way out
    bool xhigh = false;          // 4.7+: has the xhigh level, and hides thinking unless asked
    bool thinksUnasked = false;  // 5+: leaving the thinking field out does not turn it off
    bool canDisable = false;     // of those, the few that accept {"type":"disabled"}
    bool bindsReplay = false;    // thinking blocks are only valid in unedited history
    double cachedShare = 0.1;    // what input from the cache costs, as a share of the input price
};
ClaudeTraits claudeTraits(const std::string& modelId);

// "provider:model": what learned quirks and stored reasoning are filed under.
std::string modelKey(const ResolvedModel& m);

// True when this model's prompt cache is keyed on reasoning effort: changing
// it mid-conversation re-reads the whole history at full price.
bool effortKeysCache(const ResolvedModel& m);

// Request-body builders (pure, unit-tested). withSystem prepends the system
// prompt as a message, which is where the OpenAI wire carries it.
json::Value buildOpenAiBody(const ChatRequest& req, bool withSystem = false);
json::Value buildAnthropicBody(const ChatRequest& req);

// The provider's own account of a failure, "" when `v` reports none.
std::string wireError(const json::Value& v);
// The prompt did not fit the model's window (HTTP 400/413, in many wordings).
bool isContextOverflow(const std::string& err);
// The window named in such an error, or -1.
long contextLimitFromError(const std::string& err);

// Best-effort fix of model-sent tool arguments: code fences, a double-encoded
// string, raw control characters inside strings, trailing junk. Returns a
// JSON object text, or "" (with why) when the call cannot be trusted.
std::string repairToolArgs(const std::string& raw, std::string* why = nullptr);

// Incremental SSE event splitter: joins multiline data at blank-line boundaries.
// Lines not starting with "data:" are ignored (event:/comments).
// Returns payloads; "[DONE]" arrives as a payload and means end-of-stream.
// `cursor` gets what the stream says about asking for the rest of it.
struct SseCursor {
    std::string lastId;   // of the newest event that has an id
    long retryMs = 1000;  // how long to wait before that
};
std::vector<std::string> sseSplit(std::string_view chunk, std::string& carry, SseCursor* cursor = nullptr);

// Streaming accumulators (pure, unit-tested). Feed parsed data payloads.
struct OpenAiStreamAcc : Usage {
    std::string text;
    std::string reasoning;
    std::string error, stopReason;
    bool done = false;
    json::Array details;
    struct Pending {
        std::string id, name, args;
        json::Value extra{};
    };
    std::vector<Pending> pend;  // arrival order
    std::vector<size_t> slot;   // stream "index" -> pend position
    std::string model;  // first reported chunk model id ("" = unreported)
    void feed(const json::Value& payload);
    ChatResponse finish();
};
struct AnthropicStreamAcc : Usage {
    std::string text;
    std::string reasoning;
    std::string error, stopReason, stopDetail;
    bool done = false;
    json::Value usage{json::obj()};
    struct Block {
        std::string id, name, input;
        bool isTool = false;
        json::Value value{};
    };
    std::vector<Block> blocks;  // indexed by content_block "index"
    std::string model;  // message_start model id ("" = unreported)
    void feed(const json::Value& payload);
    ChatResponse finish();
};

// OpenAI Responses stream (ChatGPT Codex backend). Reasoning items are kept
// encrypted for replay to the same model, like Anthropic signed thinking.
struct CodexStreamAcc : Usage {
    std::string text, reasoning, error, stopReason;
    bool done = false;
    std::vector<ToolCall> calls;
    json::Array items;  // reasoning items for replay
    std::string model;  // completed-response model id ("" = unreported)
    void feed(const json::Value& payload);
    ChatResponse finish();
};
json::Value buildCodexBody(const ChatRequest& req);
// Codex credentials from the Codex CLI or Pi login (read-only; the refresh
// token is never rotated here). Err explains how to log in again.
struct CodexAuth {
    std::string token, accountId;
};
Result<CodexAuth> codexAuth();

// Non-streaming response parsers (pure, unit-tested).
Result<ChatResponse> parseOpenAiResponse(const json::Value& v);
Result<ChatResponse> parseAnthropicResponse(const json::Value& v);

// API key lookup: $keyEnv only (recursive children: explicit expose_env).
// The returned key must never be logged or placed in argv.
Result<std::string> providerApiKey(const ProviderCfg& prov);

// Full request over `curl`. All staging (body, headers, secrets) lives in
// a per-request parent-only dir under the state dir; nothing caller-visible.
Result<ChatResponse> chatRequest(const ChatRequest& req, const ChatCallbacks& cb);

// Delete what requests left behind when pocket crashed more than a day ago.
// Up to version 0.13.4 that included a file with the API key.
void sweepRequestFolders();
// True when the system curl binary is runnable.
bool curlAvailable();

// Context window for a model id from a /models listing body (exact id
// match; reads context_length|context_window|max_context|context|
// inputTokenLimit). Handles {"data":[...]}, Gemini {"models":[...]} and
// bare [...] shapes. -1 when unpublished.
long parseModelsContext(const std::string& body, const std::string& modelId);

// One HTTP exchange through a confined curl child. URL, headers and body are
// staged in a private directory for the length of the call, never in argv.
struct HttpCall {
    std::string url;
    std::string method{};               // "" = GET, or POST with a body
    std::vector<std::string> headers{};  // "Name: value"
    std::string body{};
    long timeoutMs = 60000, connectTimeoutSec = 5;
    size_t limit = 16U << 20;  // larger responses are refused
    size_t keep = SIZE_MAX;    // body bytes kept in the reply (onBody sees all)
    std::atomic<bool>* cancel = nullptr;
    std::function<bool(std::string_view)> onBody{};  // body as it arrives; false = heard enough
};
struct HttpReply {
    int status = 0;             // 0 = nothing answered
    std::string headers, body;  // raw header blocks, and the body
    std::string error;          // why there is no complete answer ("" = there is one)
    bool cancelled = false, timedOut = false, tooLarge = false;
    bool unsent = false;        // the request never left: no such host, no connection, no TLS
};
HttpReply httpCall(const HttpCall& call);
std::string httpHeader(const std::string& headers, const std::string& name);  // "" = absent

// Bounded GET (body "") or JSON POST through the confined provider curl.
// secretHeader (e.g. "Authorization: Bearer k") is staged in a 0600 -K
// config, never argv. Returns the 2xx body, else "HTTP n: ..." / transport.
Result<std::string> httpRequest(const std::string& url, const std::string& secretHeader,
                                const std::string& body, long timeoutMs,
                                const std::vector<std::string>& headers = {},
                                std::atomic<bool>* cancel = nullptr);
// Raw GET {base}/models body, cached per endpoint/auth ("" on failure).
// Successes expire after 10 minutes; transient failures after 5 seconds.
// `cancel` aborts the in-flight probe so a blocked UI stays interruptible.
std::string fetchModelsBody(const ProviderCfg& prov, long timeoutMs,
                            std::atomic<bool>* cancel = nullptr);
// Apply one learned quirk (see brain.h) to model options. False when it
// changes nothing, so retrying with it would only fail the same way again.
bool applyQuirk(ModelOptions& o, const std::string& quirk);

// Live context window via GET {base}/models, cached per process. Secret
// staging is internal (parent-only dir); needs no caller tmp dir.
// -1 on any failure (offline, auth, unpublished id): callers keep static.
long fetchModelContext(const ProviderCfg& prov, const std::string& modelId,
                       std::atomic<bool>* cancel = nullptr);

}  // namespace pocket
