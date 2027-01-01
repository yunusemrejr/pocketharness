// PocketHarness tests - provider bodies, SSE, streaming, cache usage.
#include "mini.h"

#include <cmath>

#include "../src/provider.h"

using namespace pocket;
using namespace pocket::test;

namespace {
ResolvedModel mkModel(const std::string& pname = "orcarouter") {
    ResolvedModel m;
    m.provider = ProviderCfg{pname, "openai", "https://api.orcarouter.ai/v1", "ORCAROUTER_API_KEY"};
    if (pname == "openrouter") m.provider.baseUrl = "https://openrouter.ai/api/v1";
    m.model = "glm-5.3-flash";
    m.context = 200000;
    m.spec = pname + ":glm-5.3-flash";
    return m;
}
}  // namespace

TEST(provider_OpenAi_Body) {
    ChatRequest req;
    req.model = mkModel();
    req.system = "sys";
    req.messages = {{"user", "hi", {}, ""}};
    req.tools = {{"read", "reads", R"({"type":"object"})"}};
    req.thinking = "off";
    json::Value b = buildOpenAiBody(req);
    CHECK_EQ(b.at("model").asStr(), std::string("glm-5.3-flash"));
    CHECK_EQ(b.at("messages").size(), (size_t)1);  // system prepended at send time
    CHECK(!b.has("system") && !b.has("reasoning_effort") && !b.has("session_id"));
    CHECK(b.at("stream").asBool(false));
    CHECK(b.at("stream_options").at("include_usage").asBool(false));
    CHECK_EQ(b.at("tools").at(0).at("function").at("name").asStr(), std::string("read"));
    // Assistant tool-call round-trip shape.
    req.messages.push_back({"assistant", "", {{"c1", "read", "{\"path\":\"x\"}"}}, ""});
    req.messages.push_back({"tool", "content", {}, "c1"});
    b = buildOpenAiBody(req);
    CHECK_EQ(b.at("messages").at(1).at("tool_calls").at(0).at("id").asStr(), std::string("c1"));
    CHECK_EQ(b.at("messages").at(2).at("tool_call_id").asStr(), std::string("c1"));
    // Thinking knob only when explicitly set.
    req.thinking = "high";
    CHECK_EQ(buildOpenAiBody(req).at("reasoning_effort").asStr(), std::string("high"));
    req.thinking = "max";
    CHECK_EQ(buildOpenAiBody(req).at("reasoning_effort").asStr(), std::string("max"));
    return "";
}

TEST(provider_OpenRouter_Session_And_Routing) {
    ChatRequest req;
    req.model = mkModel("openrouter");
    req.model.routing = "deepinfra";
    req.sessionTag = "sess-abc";
    json::Value b = buildOpenAiBody(req);
    CHECK_EQ(b.at("session_id").asStr(), std::string("sess-abc"));
    CHECK_EQ(b.at("provider").at("order").at(0).asStr(), std::string("deepinfra"));
    // Other providers: no session_id leakage (strict servers must not see it).
    req.model = mkModel("deepseek");
    b = buildOpenAiBody(req);
    CHECK(!b.has("session_id") && !b.has("provider"));
    return "";
}

TEST(provider_OpenRouter_Thinking_Off_Is_Explicit) {
    ChatRequest req;
    req.model = mkModel("openrouter");
    req.thinking = "off";
    CHECK(!buildOpenAiBody(req).has("reasoning"));  // unknown capability: send nothing
    req.model.options.thinkOff = "disable";
    CHECK(!buildOpenAiBody(req).at("reasoning").at("enabled").asBool(true));
    req.model.options.thinkOff = "low";  // mandatory reasoner: lowest effort, never its max default
    CHECK_EQ(buildOpenAiBody(req).at("reasoning").at("effort").asStr(), std::string("low"));
    req.thinking = "high";
    CHECK_EQ(buildOpenAiBody(req).at("reasoning").at("effort").asStr(), std::string("high"));
    req.model = mkModel("deepseek");
    req.model.options.thinkOff = "disable";
    req.thinking = "off";
    CHECK(!buildOpenAiBody(req).has("reasoning"));  // OpenRouter-only knob
    return "";
}

TEST(provider_Anthropic_Body) {
    ChatRequest req;
    req.model = mkModel();
    req.model.provider.protocol = "anthropic";
    req.system = "sys";
    req.messages = {{"user", "hi", {}, ""},
                    {"assistant", "", {{"t1", "read", "{\"path\":\"x\"}"}}, ""},
                    {"tool", "content", {}, "t1"}};
    req.tools = {{"read", "reads", R"({"type":"object"})"}};
    req.thinking = "low";
    json::Value b = buildAnthropicBody(req);
    CHECK_EQ(b.at("system").at(0).at("text").asStr(), std::string("sys"));
    CHECK_EQ(b.at("messages").at(1).at("content").at(0).at("type").asStr(),
             std::string("tool_use"));
    CHECK_EQ(b.at("messages").at(2).at("content").at(0).at("type").asStr(),
             std::string("tool_result"));
    CHECK(b.at("thinking").at("budget_tokens").asInt(0) > 0);
    return "";
}

TEST(provider_Sse_Split) {
    std::string carry;
    auto p = sseSplit("event: message\ndata: {\"a\":1}\n: keepalive\n\ndata: [DONE]\n\n", carry);
    CHECK_EQ(p.size(), (size_t)2);
    CHECK_EQ(p[0], std::string("{\"a\":1}"));
    p = sseSplit("data: {\"b\":", carry);
    CHECK(p.empty());  // partial line held in carry
    p = sseSplit("2}\r\n\r\n", carry);
    CHECK_EQ(p.size(), (size_t)1);
    CHECK_EQ(p[0], std::string("{\"b\":2}"));
    // Where a broken stream can be taken up again.
    SseCursor cursor;
    p = sseSplit("id: 7\nretry: 250\ndata:\n\nid:a b\r\ndata: 1\r\n\r\nid: 9\ndata: 2", carry, &cursor);
    CHECK_EQ(p.size(), (size_t)2);
    CHECK_EQ(cursor.lastId, std::string("a b"));  // event 9 is not complete
    CHECK_EQ(cursor.retryMs, 250L);
    return "";
}

TEST(provider_OpenAi_Stream_Tool_Assembly) {
    OpenAiStreamAcc acc;
    const char* chunks[] = {
        R"({"choices":[{"delta":{"content":"Hi"}}]})",
        R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"c1","function":{"name":"rea"}}]}}]})",
        R"({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"{\"pa"}}]}}]})",
        R"({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"th\":\"x\"}"}}]}}]})",
        R"({"choices":[],"usage":{"prompt_tokens":100,"completion_tokens":20,"prompt_cache_hit_tokens":80,"prompt_cache_miss_tokens":20,"cost":0.001}})",
        nullptr,
    };
    for (const char** c = chunks; *c; ++c) {
        auto v = json::parse(*c);
        CHECK(v.ok);
        acc.feed(v.value);
    }
    ChatResponse r = acc.finish();
    CHECK_EQ(r.text, std::string("Hi"));
    CHECK_EQ(r.calls.size(), (size_t)1);
    CHECK_EQ(r.calls[0].name, std::string("rea"));
    CHECK_EQ(r.calls[0].argsJson, std::string("{\"path\":\"x\"}"));
    CHECK_EQ(r.inTokens, 100L);
    CHECK_EQ(r.cacheHit, 80L);
    CHECK_EQ(r.cacheMiss, 20L);
    CHECK(r.cost > 0);
    return "";
}

TEST(provider_Anthropic_Stream) {
    AnthropicStreamAcc acc;
    const char* chunks[] = {
        R"({"type":"message_start","message":{"usage":{"input_tokens":50}}})",
        R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"t1","name":"bash"}})",
        R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"com"}})",
        R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"mand\":\"x\"}"}})",
        R"({"type":"message_delta","usage":{"output_tokens":12,"cache_read_input_tokens":40}})",
        nullptr,
    };
    for (const char** c = chunks; *c; ++c) {
        auto v = json::parse(*c);
        CHECK(v.ok);
        acc.feed(v.value);
    }
    ChatResponse r = acc.finish();
    CHECK_EQ(r.calls.size(), (size_t)1);
    CHECK_EQ(r.calls[0].argsJson, std::string("{\"command\":\"x\"}"));
    CHECK_EQ(r.inTokens, 90L);
    CHECK_EQ(r.cacheHit, 40L);
    return "";
}

TEST(provider_Response_Parsers) {
    auto v = json::parse(
        R"({"choices":[{"message":{"content":"done","tool_calls":[{"id":"c9","function":{"name":"bash","arguments":"{}"}}]}}],"usage":{"prompt_tokens":10,"completion_tokens":3}})");
    CHECK(v.ok);
    auto r = parseOpenAiResponse(v.value);
    CHECK(r.ok && r.value.calls.size() == 1 && r.value.calls[0].id == "c9");
    v = json::parse(R"({"error":{"message":"bad key"}})");
    CHECK(!parseOpenAiResponse(v.value).ok);
    v = json::parse(
        R"({"content":[{"type":"text","text":"A"},{"type":"tool_use","id":"t","name":"read","input":{"path":"p"}}],"usage":{"input_tokens":5,"output_tokens":2}})");
    auto a = parseAnthropicResponse(v.value);
    CHECK(a.ok && a.value.text == "A" && a.value.calls.size() == 1);
    return "";
}

TEST(provider_ApiKey_Lookup) {
    ProviderCfg p{"t", "openai", "https://x", "POCKETTEST_PROV_KEY"};
    EnvGuard g("POCKETTEST_PROV_KEY", "env-key");
    auto k = providerApiKey(p);
    CHECK(k.ok && k.value == "env-key");
    return "";
}

TEST(provider_Models_Gemini_Shape) {
    std::string body =
        R"({"models":[{"name":"models/gemini-flash","inputTokenLimit":1000000},)"
        R"({"name":"models/other","inputTokenLimit":32000}]})";
    CHECK_EQ(parseModelsContext(body, "gemini-flash"), 1000000L);
    CHECK_EQ(parseModelsContext(body, "missing"), -1L);
    CHECK_EQ(parseModelsContext(R"({"data":[{"id":"m","context_length":64000}]})", "m"), 64000L);
    CHECK_EQ(parseModelsContext(R"({"data":[{"id":"m"}]})", "m"), -1L);  // unpublished
    return "";
}

TEST(provider_Retry_Policy) {
    CHECK_EQ(kChatMaxAttempts, 4);
    // Transport failures retry while the answer has not started.
    CHECK(shouldRetryRequest(-1, true, false, false));
    CHECK(shouldRetryRequest(0, true, false, false));
    // Retryable HTTP statuses (rate limit / gateway trouble).
    for (int c : {429, 500, 502, 503, 504}) CHECK(shouldRetryRequest(c, false, false, false));
    // Client errors never retry: the payload is at fault, not the network.
    for (int c : {200, 400, 401, 403, 404, 422}) CHECK(!shouldRetryRequest(c, false, false, false));
    // No retry once tokens reached the UI (would duplicate output)...
    CHECK(!shouldRetryRequest(503, false, false, true));
    CHECK(!shouldRetryRequest(-1, true, false, true));
    // ...or when curl hung past our own max-time (repeating a 10-minute
    // hang is not a cooldown, it is a stall).
    CHECK(!shouldRetryRequest(-1, true, true, false));
    CHECK_EQ(retryDelayMs(1), 1000L);
    CHECK_EQ(retryDelayMs(2), 2000L);
    CHECK_EQ(retryDelayMs(3), 4000L);
    CHECK(retryDelayMs(99) <= 30000L);  // capped
    return "";
}

TEST(provider_OpenAi_Image_Body) {
    ChatRequest req;
    req.model = mkModel();
    ChatMessage m{"user", "what is this?", {}, ""};
    m.images = {{"image/png", "aGVsbG8="}};
    req.messages = {m};
    json::Value b = buildOpenAiBody(req);
    const json::Value& c = b.at("messages").at(0).at("content");
    CHECK(c.isArr() && c.size() == (size_t)2);
    CHECK_EQ(c.at(0).at("type").asStr(), std::string("text"));
    CHECK_EQ(c.at(0).at("text").asStr(), std::string("what is this?"));
    CHECK_EQ(c.at(1).at("type").asStr(), std::string("image_url"));
    CHECK_EQ(c.at(1).at("image_url").at("url").asStr(),
             std::string("data:image/png;base64,aGVsbG8="));
    // Plain messages keep the string form (no gratuitous reshaping).
    req.messages = {{"user", "hi", {}, ""}};
    CHECK(buildOpenAiBody(req).at("messages").at(0).at("content").isStr());
    return "";
}

// With "fallbacks" in the request body, another model may continue an answer the
// first one refused to finish. Calls and thinking from before that point are void.
TEST(provider_Anthropic_Server_Side_Fallback) {
    AnthropicStreamAcc acc;
    for (const char* event : {
             R"({"type":"message_start","message":{"model":"claude-opus-4-8","usage":{"input_tokens":9}}})",
             R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":"","signature":"old"}})",
             R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":"First "}})",
             R"({"type":"content_block_start","index":2,"content_block":{"type":"tool_use","id":"t1","name":"bash","input":{}}})",
             R"({"type":"content_block_delta","index":2,"delta":{"type":"input_json_delta","partial_json":"{\"command\":\"half"}})",
             R"({"type":"content_block_start","index":3,"content_block":{"type":"fallback","from":{"model":"claude-sonnet-5-6"},"to":{"model":"claude-opus-4-8"}}})",
             R"({"type":"content_block_start","index":4,"content_block":{"type":"thinking","thinking":"","signature":"new"}})",
             R"({"type":"content_block_start","index":5,"content_block":{"type":"text","text":"second"}})",
             R"({"type":"content_block_start","index":6,"content_block":{"type":"tool_use","id":"t2","name":"read","input":{"path":"a"}}})",
             R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":3}})", R"({"type":"message_stop"})"})
        acc.feed(json::parse(event).value);
    auto r = acc.finish();
    CHECK_EQ(r.error, std::string());
    CHECK_EQ(r.text, std::string("First second"));
    CHECK_EQ(r.calls.size(), (size_t)1);
    CHECK_EQ(r.calls[0].id, std::string("t2"));
    const auto& kept = r.replay.at("thinking");
    CHECK_EQ(kept.size(), (size_t)2);
    CHECK_EQ(kept.at(0).at("type").asStr(), std::string("fallback"));
    CHECK_EQ(kept.at(1).at("signature").asStr(), std::string("new"));
    return "";
}

TEST(provider_Anthropic_Image_Body) {
    ChatRequest req;
    req.model = mkModel();
    req.model.provider.protocol = "anthropic";
    ChatMessage m{"user", "describe", {}, ""};
    m.images = {{"image/jpeg", "QUJD"}};
    req.messages = {m};
    json::Value b = buildAnthropicBody(req);
    const json::Value& c = b.at("messages").at(0).at("content");
    CHECK(c.isArr() && c.size() == (size_t)2);
    CHECK_EQ(c.at(1).at("type").asStr(), std::string("image"));
    CHECK_EQ(c.at(1).at("source").at("media_type").asStr(), std::string("image/jpeg"));
    CHECK_EQ(c.at(1).at("source").at("data").asStr(), std::string("QUJD"));
    return "";
}

TEST(provider_ApiKey_Loopback_Keyless) {
    // Loopback daemons run fine without auth: empty key, no error.
    ProviderCfg local{"lm", "openai", "http://127.0.0.1:1234/v1", "POCKETTEST_MISSING_KEY"};
    unsetenv("POCKETTEST_MISSING_KEY");
    auto k = providerApiKey(local);
    CHECK(k.ok && k.value.empty());
    // Remote endpoints still demand a key.
    ProviderCfg remote{"r", "openai", "https://api.example.com/v1", "POCKETTEST_MISSING_KEY"};
    CHECK(!providerApiKey(remote).ok);
    // ...unless one is actually configured.
    EnvGuard g("POCKETTEST_MISSING_KEY", "k");
    auto k2 = providerApiKey(remote);
    CHECK(k2.ok && k2.value == "k");
    return "";
}

TEST(provider_Stream_Reasoning_Captured) {
    OpenAiStreamAcc a;
    auto v = json::parse(R"({"choices":[{"delta":{"reasoning_content":"hmm"}}]})");
    CHECK(v.ok);
    a.feed(v.value);
    CHECK_EQ(a.reasoning, std::string("hmm"));
    CHECK(a.text.empty());
    AnthropicStreamAcc b;
    auto w = json::parse(
        R"({"type":"content_block_delta","index":0,)"
        R"("delta":{"type":"thinking_delta","thinking":"deep"}})");
    CHECK(w.ok);
    b.feed(w.value);
    CHECK_EQ(b.reasoning, std::string("deep"));
    CHECK(b.text.empty());
    return "";
}

TEST(provider_Model_Options_And_Thinking_Budgets) {
    ChatRequest req;
    req.model = resolveModel(defaultConfig(), "openai:test").value;
    req.thinking = "none";
    req.sessionTag = "stable";
    auto b = buildOpenAiBody(req);
    CHECK(b.has("max_completion_tokens") && !b.has("max_tokens"));
    CHECK_EQ(b.at("reasoning_effort").asStr(), std::string("none"));
    CHECK_EQ(b.at("prompt_cache_key").asStr(), std::string("stable"));
    req.model.options.streamUsage = false;
    req.model.options.reasoning = "none";
    b = buildOpenAiBody(req);
    CHECK(!b.has("stream_options") && !b.has("reasoning_effort"));
    req.model = mkModel();
    req.model.provider.protocol = "anthropic";
    req.messages = {{"user", "hi", {}, ""}};
    req.maxTokens = 1500;
    for (const char* level : {"minimal", "low", "medium", "high", "xhigh", "max"}) {
        req.thinking = level;
        b = buildAnthropicBody(req);
        long budget = b.at("thinking").at("budget_tokens").asInt();
        CHECK(budget >= 1024 && budget < req.maxTokens);
    }
    req.model.options.reasoning = "adaptive";
    b = buildAnthropicBody(req);
    CHECK_EQ(b.at("thinking").at("type").asStr(), std::string("adaptive"));
    CHECK_EQ(b.at("output_config").at("effort").asStr(), std::string("max"));
    CHECK(b.at("messages").at(0).at("content").at(0).has("cache_control"));
    return "";
}

namespace {
ResolvedModel claude(const std::string& id, const std::string& provider = "anthropic") {
    return resolveModel(defaultConfig(), provider + ":" + id).value;
}

size_t countMarks(const json::Value& v) {
    size_t n = v.has("cache_control") ? 1 : 0;
    for (const auto& e : v.asArr()) n += countMarks(e);
    for (const auto& [k, e] : v.asObj()) n += countMarks(e);
    return n;
}

json::Value withoutMarks(json::Value v) {
    if (v.isArr()) for (auto& e : v.asArr()) e = withoutMarks(std::move(e));
    if (v.isObj()) {
        v.asObj().erase("cache_control");
        for (auto& [k, e] : v.asObj()) e = withoutMarks(std::move(e));
    }
    return v;
}
}  // namespace

TEST(provider_Claude_Traits_From_Model_Ids) {
    struct Case { const char* id; bool effort, xhigh, unasked, canDisable, binds; };
    for (const Case& c : {
             Case{"claude-3-5-sonnet-20241022", false, false, false, false, false},
             Case{"claude-opus-4-20250514", false, false, false, false, false},
             Case{"claude-opus-4-1-20250805", false, false, false, false, false},
             Case{"claude-sonnet-4-5@20250929", false, false, false, false, false},
             Case{"claude-2.1", false, false, false, false, false},
             Case{"claude-instant-1.2", false, false, false, false, false},
             Case{"claude-sonnet-4-6", true, false, false, false, false},
             Case{"anthropic/claude-opus-4.7", true, true, false, false, false},
             Case{"us.anthropic.claude-opus-4-7-v1:0", true, true, false, false, false},
             Case{"claude-opus-5-v1:0", true, true, true, true, false},
             Case{"claude-opus-5-preview-12", true, true, true, true, false},
             Case{"claude-sonnet-5", true, true, true, true, false},
             Case{"claude-fable-5", true, true, true, false, false},
             Case{"claude-fable-5-1", true, true, true, false, true},
             Case{"claude-haiku-5-5", true, true, true, true, true},
             Case{"claude-sonnet-5-6", true, true, true, false, true},
             Case{"~anthropic/claude-opus-latest", true, true, true, false, true}}) {
        const auto t = claudeTraits(c.id);
        if (!t.claude || t.effort != c.effort || t.xhigh != c.xhigh || t.thinksUnasked != c.unasked ||
            t.canDisable != c.canDisable || t.bindsReplay != c.binds) return std::string("wrong traits for ") + c.id;
    }
    CHECK(!claudeTraits("glm-5.3-flash").claude && !claudeTraits("glm-5.3-flash").effort);
    return "";
}

TEST(provider_Claude_Thinking_Follows_The_Model_Generation) {
    ChatRequest req;
    req.messages = {{"user", "hi", {}, ""}};
    req.maxTokens = 32000;
    // Up to 4.5: a token budget. 4.6 and later reject that and take an effort.
    req.model = claude("claude-haiku-4-5");
    req.thinking = "high";
    auto b = buildAnthropicBody(req);
    CHECK(b.at("thinking").at("budget_tokens").asInt() == 16000 && !b.has("output_config"));
    req.model = claude("claude-sonnet-4-6");
    req.thinking = "xhigh";  // a level that arrived one version later
    b = buildAnthropicBody(req);
    CHECK(b.at("thinking").at("type").asStr() == "adaptive" && !b.at("thinking").has("budget_tokens"));
    CHECK(b.at("output_config").at("effort").asStr() == "high" && !b.at("thinking").has("display"));
    req.model = claude("claude-sonnet-5-6");
    b = buildAnthropicBody(req);
    CHECK(b.at("output_config").at("effort").asStr() == "xhigh");
    // These stream empty thinking unless a summary is asked for.
    CHECK(b.at("thinking").at("display").asStr() == "summarized");
    // Off: silence where silence means off, otherwise the cheapest accepted form.
    req.thinking = "off";
    b = buildAnthropicBody(req);
    CHECK(!b.has("thinking") && b.at("output_config").at("effort").asStr() == "low");
    req.model = claude("claude-haiku-5-5");
    b = buildAnthropicBody(req);
    CHECK(b.at("thinking").at("type").asStr() == "disabled" && !b.has("output_config"));
    req.model = claude("claude-opus-4-7");
    b = buildAnthropicBody(req);
    CHECK(!b.has("thinking") && !b.has("output_config"));
    // Another vendor's model behind the same protocol keeps the budget form.
    req.model = claude("MiniMax-M2.7", "minimax");
    req.thinking = "low";
    CHECK(buildAnthropicBody(req).at("thinking").at("type").asStr() == "enabled");
    // An explicit setting beats the model id.
    req.model = claude("claude-sonnet-5-6");
    req.model.options.reasoning = "budget";
    CHECK(buildAnthropicBody(req).at("thinking").at("type").asStr() == "enabled");
    return "";
}

TEST(provider_Cache_Marks_Move_Without_Rewriting_The_Prefix) {
    // The whole point of a marker: everything before it must be byte-identical
    // on the next request. Compare a conversation with its own continuation.
    for (const char* wire : {"anthropic", "openrouter"}) {
        const bool anthropic = std::string(wire) == "anthropic";
        ChatRequest req;
        req.model = anthropic ? claude("claude-sonnet-5-6") : claude("anthropic/claude-sonnet-5.6", "openrouter");
        req.system = "stable system";
        req.tools = {{"read", "reads", R"({"type":"object"})"}, {"bash", "runs", R"({"type":"object"})"}};
        req.thinking = "medium";
        auto build = [&] { return anthropic ? buildAnthropicBody(req) : buildOpenAiBody(req, true); };
        ChatMessage withImage{"user", "look", {}, ""};
        withImage.images = {{"image/png", "QUJD"}};
        std::vector<ChatMessage> all = {{"user", "first", {}, ""},
                                        {"assistant", "", {{"a", "read", "{}"}, {"b", "read", "{}"}}, ""},
                                        {"tool", "one", {}, "a"}, {"tool", "two", {}, "b"},
                                        {"assistant", "done", {}, ""}, withImage,
                                        {"assistant", "", {{"c", "bash", "{}"}}, ""}, {"tool", "", {}, "c"}};
        std::string before;
        size_t ended = 0;  // messages in the last request
        for (size_t n = 1; n <= all.size(); ++n) {
            if (all[n - 1].role == "assistant" || (n < all.size() && all[n].role == "tool")) continue;  // never sent like that
            req.messages.assign(all.begin(), all.begin() + (long)n);
            const auto body = build();
            const auto& messages = body.at("messages");
            // One marker ends the stable part, one the conversation, and one stays
            // where the last request ended. An empty text cannot be marked.
            const bool bare = n == all.size() && !anthropic;
            if (countMarks(body) != (size_t)(ended && !bare ? 3 : 2)) return std::string(wire) + ": wrong number of markers at " + std::to_string(n);
            if (!bare && !countMarks(messages.at(messages.size() - 1))) return std::string(wire) + ": the newest message is not marked";
            if (ended && !countMarks(messages.at(ended - 1))) return std::string(wire) + ": the last request cannot be found at " + std::to_string(n);
            ended = messages.size();
            std::string now = json::stringify(withoutMarks(messages));
            now.pop_back();  // the closing bracket
            if (!before.empty() && !startsWith(now, before)) return std::string(wire) + ": prefix changed at " + std::to_string(n);
            before = now;
        }
    }
    return "";
}

TEST(provider_Cache_Marks_Skip_Blocks_That_Cannot_Carry_One) {
    ChatRequest req;
    req.model = claude("claude-sonnet-5-6");
    ChatMessage thought{"assistant", "", {}, ""};
    thought.replay = json::parse(R"({"model":")" + modelKey(req.model) + R"(","thinking":[{"type":"thinking","thinking":"hm","signature":"s"}]})").value;
    req.messages = {{"user", "first", {}, ""}, thought, {"user", "", {}, ""}};
    const auto messages = buildAnthropicBody(req).at("messages");
    CHECK_EQ(messages.at(1).at("content").at(0).at("type").asStr(), std::string("thinking"));
    CHECK_EQ(countMarks(messages.at(0)), (size_t)1);
    CHECK_EQ(countMarks(messages), (size_t)1);
    return "";
}

TEST(provider_Cache_Marks_Only_Where_They_Are_Understood) {
    ChatRequest req;
    req.system = "stable system";
    req.messages = {{"user", "hi", {}, ""}};
    auto marks = [&](const ResolvedModel& m) {
        req.model = m;
        return countMarks(m.provider.protocol == "anthropic" ? buildAnthropicBody(req) : buildOpenAiBody(req, true));
    };
    CHECK(marks(claude("claude-sonnet-5-6")) == 2 && marks(claude("MiniMax-M2.7", "minimax")) == 2);
    CHECK(marks(claude("anthropic/claude-sonnet-5", "openrouter")) == 2 && marks(claude("qwen/qwen4-coder", "openrouter")) == 2);
    // Automatic caching everywhere else; a strict server may reject the field.
    CHECK(marks(claude("z-ai/glm-5.3", "openrouter")) == 0 && marks(claude("gpt-6", "openai")) == 0 && marks(mkModel()) == 0);
    CHECK(buildOpenAiBody(req).at("messages").at(0).at("content").isStr());
    ResolvedModel gateway = mkModel();
    gateway.options.explicitCache = true;
    CHECK(marks(gateway) == 2);
    ResolvedModel uncached = claude("claude-sonnet-5-6");
    uncached.options.promptCache = false;
    CHECK(marks(uncached) == 0);
    // Writing a cache entry costs extra: not for a prefix nobody asks for again.
    req.reusePrefix = false;
    CHECK(marks(claude("claude-sonnet-5-6")) == 0);
    req.reusePrefix = true;
    ResolvedModel hour = claude("claude-sonnet-5-6");
    hour.options.cacheTtl = "1h";
    req.model = hour;
    const auto b = buildAnthropicBody(req);
    CHECK(b.at("system").at(0).at("cache_control").at("ttl").asStr() == "1h");
    CHECK(b.at("messages").at(0).at("content").at(0).at("cache_control").at("ttl").asStr() == "1h");
    return "";
}

TEST(provider_One_Off_Prompts_Are_Not_Stored_Where_That_Costs) {
    ChatRequest req;
    req.messages = {{"user", "review this", {}, ""}};
    auto refuses = [&](const std::string& model, bool oneOff, double write = 2.5, const std::string& provider = "openrouter") {
        req.model = claude(model, provider);
        req.model.options.inPrice = 2;
        req.model.options.cacheWritePrice = write;
        req.reusePrefix = !oneOff;
        return buildOpenAiBody(req).at("prompt_cache_options").at("mode").asStr() == "explicit";
    };
    CHECK(refuses("openai/gpt-6.2-sol", true) && refuses("~openai/gpt-sol-latest", true));
    CHECK(!refuses("openai/gpt-6.2-sol", false));    // the conversation is read again
    CHECK(!refuses("openai/gpt-5.5", true, -1));     // stores for free
    CHECK(!refuses("qwen/qwen4-max", true) && !refuses("anthropic/claude-opus-5.6", true));  // store only what is marked
    CHECK(!refuses("openai/gpt-6.2-sol", true, 2.5, "groq"));  // nobody documents it there
    CHECK(effortKeysCache(claude("~openai/gpt-sol-latest", "openrouter")) && effortKeysCache(claude("openai/gpt-oss-120b", "groq")));
    CHECK(!effortKeysCache(claude("z-ai/glm-5.3", "openrouter")));
    req.model = claude("openai/gpt-6.2-sol", "openrouter");
    req.model.options.inPrice = 2;
    req.model.options.cacheWritePrice = 2.5;
    req.model.options.promptCache = false;  // no caching hints at all
    CHECK(!buildOpenAiBody(req).has("prompt_cache_options"));
    return "";
}

TEST(provider_Session_Pin_Uses_What_The_Host_Documents) {
    ChatRequest req;
    req.messages = {{"user", "hi", {}, ""}};
    req.sessionTag = "s-1";
    auto field = [&](const std::string& provider, const std::string& name) {
        req.model = claude("some-model", provider);
        return buildOpenAiBody(req).at(name).asStr();
    };
    CHECK(field("openrouter", "session_id") == "s-1" && field("openai", "prompt_cache_key") == "s-1");
    CHECK(field("moonshot", "prompt_cache_key") == "s-1" && field("fireworks", "prompt_cache_key") == "s-1");
    CHECK(field("groq", "prompt_cache_key").empty() && field("xai", "prompt_cache_key").empty());  // xAI takes a header
    req.model = claude("some-model", "groq");
    req.model.provider.sessionKey = "user";
    CHECK(buildOpenAiBody(req).at("user").asStr() == "s-1" && buildAnthropicBody(req).at("user").asStr() == "s-1");
    req.model.options.promptCache = false;
    CHECK(!buildOpenAiBody(req).has("user"));
    return "";
}

TEST(provider_Body_Settings_Win_Over_Pockets_Own) {
    ChatRequest req;
    req.model = mkModel();
    req.messages = {{"user", "hi", {}, ""}};
    req.model.options.body = json::parse(R"({"temperature":0.2,"stream_options":null,"provider":{"sort":"price"}})").value;
    auto b = buildOpenAiBody(req);
    CHECK(b.at("temperature").asNum() == 0.2 && !b.has("stream_options") && b.at("provider").at("sort").asStr() == "price");
    CHECK(b.at("messages").size() == 1);
    req.model.provider.protocol = "anthropic";
    CHECK(buildAnthropicBody(req).at("temperature").asNum() == 0.2);
    return "";
}

TEST(provider_Unsupported_Effort_Levels_Use_The_Nearest_One) {
    ChatRequest req;
    req.model = mkModel();
    req.messages = {{"user", "hi", {}, ""}};
    req.model.options.efforts = "low,medium,high";
    auto sent = [&](const char* level) {
        req.thinking = level;
        return buildOpenAiBody(req).at("reasoning_effort").asStr();
    };
    CHECK(sent("max") == "high" && sent("xhigh") == "high" && sent("medium") == "medium" && sent("minimal") == "low");
    // Off is silence on an unknown host. OpenAI thinks when told nothing.
    CHECK(sent("off").empty());
    req.model = claude("gpt-6", "openai");
    CHECK(sent("off") == "none");
    req.model.options.efforts = "minimal,low,high";
    CHECK(sent("off") == "minimal" && sent("medium") == "low");
    return "";
}

TEST(provider_Gemini_Signatures_Return_With_Their_Calls) {
    OpenAiStreamAcc acc;
    acc.feed(json::parse(R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"g1","function":{"name":"read","arguments":"{}"},
        "extra_content":{"google":{"thought_signature":"sig-1"}}}]},"finish_reason":"tool_calls"}]})").value);
    auto r = acc.finish();
    CHECK(r.calls.size() == 1 && r.calls[0].extra.at("google").at("thought_signature").asStr() == "sig-1");
    ChatRequest req;
    req.model = claude("gemini-3.1-pro", "gemini");
    ChatMessage own{"assistant", "", {{"g1", "read", "{}"}}, ""};
    own.replay = json::Object{{"model", "gemini:gemini-3.1-pro"}, {"tool_extra", json::Object{{"g1", r.calls[0].extra}}}};
    ChatMessage foreign{"assistant", "", {{"f1", "read", "{}"}, {"f2", "read", "{}"}}, ""};
    req.messages = {{"user", "go", {}, ""}, own, {"tool", "r", {}, "g1"}, foreign, {"tool", "r", {}, "f1"}, {"tool", "r", {}, "f2"}};
    auto signature = [&](const json::Value& body, size_t message, size_t call) {
        return body.at("messages").at(message).at("tool_calls").at(call).at("extra_content").at("google").at("thought_signature").asStr();
    };
    auto b = buildOpenAiBody(req);
    CHECK_EQ(signature(b, 1, 0), std::string("sig-1"));
    // A turn another model produced has none; the first call must say so.
    CHECK_EQ(signature(b, 3, 0), std::string("skip_thought_signature_validator"));
    CHECK(signature(b, 3, 1).empty());
    // Nobody else ever sees the field.
    req.model = mkModel();
    b = buildOpenAiBody(req);
    CHECK(signature(b, 1, 0).empty() && signature(b, 3, 0).empty());
    return "";
}

TEST(provider_Wire_Errors_Keep_The_Upstream_Reason) {
    auto error = [](const char* text) { return wireError(json::parse(text).value); };
    CHECK(error(R"({"error":null,"choices":[]})").empty() && error(R"({"error":{}})").empty() && error(R"({"error":false})").empty());
    CHECK_EQ(error(R"({"error":"model not loaded"})"), std::string("model not loaded"));
    CHECK_EQ(error(R"([{"error":{"message":"bad key","code":400}}])"), std::string("bad key"));
    const std::string routed = error(R"({"error":{"message":"Provider returned error","code":400,"metadata":{"provider_name":"Anthropic",
        "raw":"{\"type\":\"error\",\"error\":{\"message\":\"prompt is too long: 210000 tokens > 200000 maximum\"}}"}}})");
    CHECK_EQ(routed, std::string("Provider returned error (Anthropic: prompt is too long: 210000 tokens > 200000 maximum)"));
    CHECK_EQ(error(R"({"error":{"message":"Invalid value: 'x'.","param":"reasoning_effort"}})"), std::string("Invalid value: 'x'. (reasoning_effort)"));
    CHECK_EQ(error(R"({"error":{"message":"model is unknown","param":"model"}})"), std::string("model is unknown"));
    // An explicit null is a normal chunk, not a failure.
    OpenAiStreamAcc acc;
    acc.feed(json::parse(R"({"error":null,"choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}]})").value);
    auto r = acc.finish();
    CHECK(r.error.empty() && r.text == "ok");
    return "";
}

TEST(provider_Context_Overflow_Is_Recognized) {
    struct Case { const char* text; long limit; };
    for (const Case& c : {
             Case{"HTTP 400: prompt is too long: 208310 tokens > 200000 maximum", 200000},
             Case{"HTTP 400: input length and `max_tokens` exceed context limit: 190000 + 21333 > 200000, decrease input length", 200000},
             Case{"HTTP 400: This model's maximum context length is 131,072 tokens. However, you requested 140000 tokens", 131072},
             Case{"HTTP 400: the request exceeds the available context size (32768 tokens), try increasing it", 32768},
             Case{"HTTP 400: The input token count (1200000) exceeds the maximum number of tokens allowed (1048576).", 1048576},
             Case{"HTTP 400: Invalid request: Your request exceeded model token limit: 262144 (requested: 300000)", 262144},
             Case{"HTTP 413: Request too large", -1}, Case{"context_length_exceeded", -1}}) {
        if (!isContextOverflow(c.text)) return std::string("not recognized: ") + c.text;
        if (contextLimitFromError(c.text) != c.limit) return std::string("wrong limit: ") + c.text;
    }
    for (const char* other : {"HTTP 429: too many tokens per minute, context length unaffected", "HTTP 401: invalid key",
                              "HTTP 400: max_tokens is too large", "cancelled", ""})
        if (isContextOverflow(other)) return std::string("mistaken for an overflow: ") + other;
    return "";
}

TEST(provider_List_Cost_Prices_Cache_Traffic) {
    ModelOptions o;
    Usage u;
    u.inTokens = 1000000;
    u.outTokens = 100000;
    CHECK(listCost(o, u) == -1);
    o.inPrice = 4;
    o.outPrice = 20;
    CHECK(std::fabs(listCost(o, u) - 6) < 1e-9);
    u.cacheHit = 800000;
    u.cacheWrite = 100000;
    CHECK(std::fabs(listCost(o, u) - (0.1 * 4 + 0.8 * 1 + 0.1 * 5 + 2)) < 1e-9);  // estimated cache prices
    o.cacheTtl = "1h";  // costs twice the input price to write
    CHECK(std::fabs(listCost(o, u) - (0.1 * 4 + 0.8 * 1 + 0.1 * 8 + 2)) < 1e-9);
    o.cacheReadPrice = 0.2;
    o.cacheWritePrice = 8;
    CHECK(std::fabs(listCost(o, u) - (0.1 * 4 + 0.8 * 0.2 + 0.1 * 8 + 2)) < 1e-9);
    u.inTokens = -1;
    CHECK(listCost(o, u) == -1);
    return "";
}

TEST(provider_Usage_Denominators_And_Stream_Errors) {
    auto v = json::parse(R"({"choices":[{"message":{"content":"ok"}}],"usage":{"prompt_tokens":1000,"prompt_tokens_details":{"cached_tokens":200}}})");
    auto r = parseOpenAiResponse(v.value);
    CHECK(r.ok && r.value.cacheHit == 200 && r.value.cacheMiss == 800);
    v = json::parse(R"({"content":[{"type":"text","text":"ok"}],"usage":{"input_tokens":50,"cache_creation_input_tokens":200,"cache_read_input_tokens":750,"output_tokens":10}})");
    r = parseAnthropicResponse(v.value);
    CHECK(r.ok && r.value.inTokens == 1000 && r.value.cacheMiss == 250 && r.value.cacheWrite == 200);
    v = json::parse(R"({"choices":[{"message":{"content":"ok"}}],"usage":{"prompt_tokens":1000,"cached_tokens":600}})");
    r = parseOpenAiResponse(v.value);  // Moonshot reports it at the top level
    CHECK(r.ok && r.value.cacheHit == 600 && r.value.cacheMiss == 400 && r.value.cacheWrite == -1);
    OpenAiStreamAcc a;
    a.feed(json::parse(R"({"choices":[{"delta":{"tool_calls":[{"index":1e300}]}}]})").value);
    CHECK(!a.error.empty() && a.pend.empty());
    AnthropicStreamAcc c;
    c.feed(json::parse(R"({"type":"error","error":{"message":"overloaded"}})").value);
    CHECK_EQ(c.finish().error, std::string("overloaded"));
    v = json::parse(R"({"content":[{"type":"text","text":"ok"}],"usage":{"input_tokens":8e18,"cache_creation_input_tokens":8e18,"cache_read_input_tokens":8e18}})");
    r = parseAnthropicResponse(v.value);
    CHECK(r.ok && r.value.inTokens == -1);  // hostile usage cannot overflow counters
    CHECK_EQ(retryDelayMs(999), 30000L);
    CHECK_EQ(retryAfterMs("HTTP/1.1 429\r\nRetry-After: 8\r\n"), 8000L);
    CHECK_EQ(retryAfterMs("Retry-After: 99999\r\n"), 60000L);
    // Of several responses to one request, such as a proxy's, the last one counts.
    CHECK_EQ(retryAfterMs("HTTP/1.1 503\r\nRetry-After: 8\r\n\r\nHTTP/1.1 429\r\n\r\n"), 0L);
    CHECK_EQ(httpHeader("HTTP/1.1 200 Connected\r\nLocation: a\r\n\r\nHTTP/1.1 404\r\nServer: b\r\n\r\n", "location"), std::string());
    return "";
}

TEST(provider_Reasoning_Replay_And_Grouped_Results) {
    AnthropicStreamAcc acc;
    for (const char* s : {
        R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":"","signature":""}})",
        R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"plan"}})",
        R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"sig"}})"})
        acc.feed(json::parse(s).value);
    auto reply = acc.finish();
    ChatRequest req;
    req.model = mkModel();
    ChatMessage m{"assistant", "", {{"a", "read", "{}"}, {"b", "read", "{}"}}, ""};
    m.replay = reply.replay;
    m.replay.asObj()["model"] = req.model.provider.name + ":" + req.model.model;
    req.messages = {{"user", "q", {}, ""}, m, {"tool", "A", {}, "a"}, {"tool", "B", {}, "b"}};
    auto b = buildAnthropicBody(req);
    CHECK_EQ(b.at("messages").size(), (size_t)3);
    CHECK_EQ(b.at("messages").at(2).at("content").size(), (size_t)2);
    CHECK_EQ(b.at("messages").at(1).at("content").at(0).at("signature").asStr(), std::string("sig"));
    req.model.model = "different";
    b = buildAnthropicBody(req);
    CHECK_EQ(b.at("messages").at(1).at("content").at(0).at("type").asStr(), std::string("tool_use"));
    return "";
}

TEST(provider_DeepSeek_Tool_History_Preserves_Reasoning_Across_User_Turns) {
    ChatRequest req;
    req.model = mkModel("deepseek");
    req.thinking = "high";
    req.tools = {{"read", "read a file", R"({"type":"object"})"}};
    ChatMessage tool{"assistant", "", {{"one", "read", "{}"}}, ""};
    ChatMessage final{"assistant", "first answer", {}, ""};
    const std::string tag = req.model.provider.name + ":" + req.model.model;
    tool.replay = json::Object{{"model", tag}, {"reasoning_content", "tool reasoning"}};
    final.replay = json::Object{{"model", tag}, {"reasoning_content", "answer reasoning"}};
    req.messages = {{"user", "first request", {}, ""}, tool,
                    {"tool", "result", {}, "one"}, final, {"user", "next request", {}, ""}};
    // DeepSeek's thinking-mode contract requires all prior reasoning while
    // tools are present, including final answers before a new user turn.
    const auto body = buildOpenAiBody(req);
    CHECK(body.at("messages").at(1).at("reasoning_content").asStr() == "tool reasoning");
    CHECK(body.at("messages").at(3).at("reasoning_content").asStr() == "answer reasoning");
    return "";
}

TEST(provider_DeepSeek_Foreign_Or_Thinkless_Turns_Replay_Empty_Reasoning) {
    ChatRequest req;
    req.model = mkModel("deepseek");
    req.thinking = "high";
    req.tools = {{"read", "read a file", R"({"type":"object"})"}};
    ChatMessage fallback{"assistant", "", {{"one", "read", "{}"}}, ""};
    fallback.replay = json::Object{{"model", "orcarouter:glm-5.3-flash"}, {"reasoning_content", "glm thoughts"}};
    ChatMessage thinkless{"assistant", "", {{"two", "read", "{}"}}, ""};
    req.messages = {{"user", "go", {}, ""}, fallback, {"tool", "r1", {}, "one"}, thinkless, {"tool", "r2", {}, "two"}};
    // Live API: a tool-call turn without reasoning_content is a 400; "" is accepted.
    auto body = buildOpenAiBody(req);
    CHECK(body.at("messages").at(1).at("reasoning_content").asStr() == "");
    CHECK(body.at("messages").at(3).at("reasoning_content").asStr() == "");
    CHECK(body.at("thinking").at("type").asStr() == "enabled");
    // DeepSeek thinks by default: reasoning "none" must disable it explicitly.
    req.model.options.reasoning = "none";
    req.thinking = "auto";
    CHECK(buildOpenAiBody(req).at("thinking").at("type").asStr() == "disabled");
    // Other OpenAI-compatible hosts never see the field.
    req.model = mkModel();
    CHECK(!buildOpenAiBody(req).at("messages").at(3).has("reasoning_content"));
    return "";
}

TEST(provider_Sse_Multiline_And_Key_Injection) {
    std::string carry;
    CHECK(sseSplit("data: {\"x\":\n", carry).empty());
    auto events = sseSplit("data: 1}\r\n\r\n", carry);
    CHECK(events.size() == 1 && json::parse(events[0]).ok);
    ProviderCfg p{"test", "openai", "https://example.test", "POCKET_BAD_KEY"};
    EnvGuard key("POCKET_BAD_KEY", "key\"\nurl = \"https://evil.test");
    CHECK(!providerApiKey(p).ok);
    return "";
}

TEST(provider_Anthropic_Malformed_Block_Does_Not_Throw) {
    AnthropicStreamAcc acc;
    acc.feed(json::parse(R"({"type":"content_block_start","index":0,"content_block":"malformed"})").value);
    acc.feed(json::parse(R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"x"}})").value);
    acc.feed(json::parse(R"({"type":"message_stop"})").value);
    CHECK(!acc.finish().error.empty());
    return "";
}

TEST(provider_Stream_Error_Preserves_Reported_Usage) {
    OpenAiStreamAcc acc;
    acc.feed(json::parse(R"({"error":{"message":"failed"},"usage":{"prompt_tokens":24,"completion_tokens":12,"cost":0.125}})").value);
    auto result = acc.finish();
    CHECK(result.error == "failed" && result.inTokens == 24 && result.outTokens == 12 && result.cost == 0.125);
    return "";
}

TEST(provider_Streamed_Thoughts_Go_Back_As_They_Came) {
    auto collected = [](std::vector<const char*> pieces) {
        OpenAiStreamAcc acc;
        for (const char* piece : pieces)
            acc.feed(json::parse(std::string(R"({"choices":[{"delta":{"reasoning_details":[)") + piece + "]}}]}").value);
        ChatResponse r = acc.finish();
        return r.error.empty() ? json::stringify(r.replay) : r.error;
    };
    // Claude: text, its signature, a second thought that got the same index, and a redacted one.
    CHECK_EQ(collected({R"({"type":"reasoning.text","text":"Let me ","signature":null,"format":"anthropic-claude-v1","index":0})",
                        R"({"type":"reasoning.text","text":"look.","format":"anthropic-claude-v1","index":0})",
                        R"({"type":"reasoning.text","text":"","signature":"S1","format":"anthropic-claude-v1","index":0})",
                        R"({"type":"reasoning.text","signature":"S1","format":"anthropic-claude-v1","index":0})",
                        R"({"type":"reasoning.text","text":"Now this.","signature":"","format":"anthropic-claude-v1","index":0})",
                        R"({"type":"reasoning.text","signature":"S2","format":"anthropic-claude-v1","index":0})",
                        R"({"type":"reasoning.encrypted","data":"R1","format":"anthropic-claude-v1","index":5})"}),
             R"({"reasoning_details":[{"format":"anthropic-claude-v1","index":0,"signature":"S1","text":"Let me look.","type":"reasoning.text"},)"
             R"({"format":"anthropic-claude-v1","index":0,"signature":"S2","text":"Now this.","type":"reasoning.text"},)"
             R"({"data":"R1","format":"anthropic-claude-v1","index":5,"type":"reasoning.encrypted"}]})");
    // OpenAI: a summary and the encrypted original, both at index 0.
    CHECK_EQ(collected({R"({"type":"reasoning.summary","summary":"Plan: ","index":0})", R"({"type":"reasoning.summary","summary":"read","index":1})",
                        R"({"type":"reasoning.encrypted","data":"AA","id":"rs_1","index":0})"}),
             R"({"reasoning_details":[{"index":0,"summary":"Plan: read","type":"reasoning.summary"},{"data":"AA","id":"rs_1","index":0,"type":"reasoning.encrypted"}]})");
    // Gemini: one signature per call, without any index. Its unsigned text cannot go back.
    CHECK_EQ(collected({R"({"type":"reasoning.text","text":"Hm.","format":"google-gemini-v1"})",
                        R"({"type":"reasoning.encrypted","data":"G1","id":"c1","format":"google-gemini-v1"})",
                        R"({"type":"reasoning.encrypted","data":"G2","id":"c2","format":"google-gemini-v1"})"}),
             R"({"reasoning_details":[{"data":"G1","format":"google-gemini-v1","id":"c1","type":"reasoning.encrypted"},)"
             R"({"data":"G2","format":"google-gemini-v1","id":"c2","type":"reasoning.encrypted"}]})");
    CHECK_EQ(collected({R"({"type":"reasoning.text","text":"Hm.","format":"google-gemini-v1","index":0})"}), "{}");
    // Everyone else signs nothing, and some count up with every piece.
    CHECK_EQ(collected({R"({"type":"reasoning.text","text":"a","format":"unknown","index":7})", R"({"type":"reasoning.text","text":"b","format":"unknown","index":8})",
                        R"({"type":"reasoning.text","text":"c","format":"unknown","index":9000})"}),
             R"({"reasoning_details":[{"format":"unknown","index":7,"text":"abc","type":"reasoning.text"}]})");
    // Different types never mix.
    CHECK_EQ(collected({R"({"type":"reasoning.summary","summary":"Plan"})", R"({"type":"reasoning.text","text":"Look"})",
                        R"({"type":"reasoning.encrypted","data":"E"})", R"({"type":"reasoning.text","text":"Act"})"}),
             R"({"reasoning_details":[{"summary":"Plan","type":"reasoning.summary"},{"text":"Look","type":"reasoning.text"},)"
             R"({"data":"E","type":"reasoning.encrypted"},{"text":"Act","type":"reasoning.text"}]})");
    // Nor do kinds of entries pocket has never heard of.
    CHECK_EQ(collected({R"({"type":"reasoning.new","id":"1"})", R"({"type":"reasoning.new","id":"2"})"}),
             R"({"reasoning_details":[{"id":"1","type":"reasoning.new"},{"id":"2","type":"reasoning.new"}]})");
    CHECK_EQ(collected(std::vector<const char*>(1025, R"({"type":"reasoning.encrypted","data":"x"})")), "too many reasoning entries");
    // A whole reply instead of a stream follows the same rule.
    auto whole = parseOpenAiResponse(json::parse(R"({"choices":[{"message":{"content":"ok","reasoning_details":[
        {"type":"reasoning.text","text":"unsigned","format":"anthropic-claude-v1"},{"type":"reasoning.text","text":"t","signature":"S","format":"anthropic-claude-v1"}]}}]})").value);
    CHECK_EQ(json::stringify(whole.value.replay), R"({"reasoning_details":[{"format":"anthropic-claude-v1","signature":"S","text":"t","type":"reasoning.text"}]})");
    return "";
}

TEST(provider_Stream_Errors_Are_Final) {
    // Whatever follows, a call that lost a piece on the way must not run.
    auto event = [](const char* text) { return json::parse(text).value; };
    for (const char* fault : {R"({"error":{"message":"upstream closed"}})", R"({"choices":[{"delta":{"tool_calls":[{"index":64,"function":{"arguments":"x"}}]}}]})"}) {
        OpenAiStreamAcc acc;
        acc.feed(event(R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"c","function":{"name":"bash","arguments":"{\"cmd\":\"rm -rf /tmp/build"}}]}}]})"));
        acc.feed(event(fault));
        acc.feed(event(R"({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":" && make\"}"}}]},"finish_reason":"tool_calls"}]})"));
        acc.feed(event(R"({"choices":[],"usage":{"prompt_tokens":5,"completion_tokens":2}})"));
        CHECK(!acc.finish().error.empty());
    }
    AnthropicStreamAcc claude;
    claude.feed(event(R"({"type":"error","error":{"message":"overloaded"}})"));
    claude.feed(event(R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":2}})"));
    claude.feed(event(R"({"type":"message_stop"})"));
    CHECK_EQ(claude.finish().error, "overloaded");
    CodexStreamAcc codex;
    codex.feed(event(R"({"type":"error","message":"lost"})"));
    codex.feed(event(R"({"type":"response.completed","response":{"usage":{"input_tokens":3}}})"));
    CHECK_EQ(codex.finish().error, "lost");
    return "";
}

TEST(provider_ServedModel_Captured_Per_Protocol) {
    // OpenAI: top-level chunk model, first wins.
    OpenAiStreamAcc oacc;
    oacc.feed(json::parse(R"({"model":"gpt-x","choices":[{"delta":{"content":"Hi"}}]})").value);
    oacc.feed(json::parse(R"({"model":"gpt-y","choices":[{"delta":{},"finish_reason":"stop"}]})").value);
    CHECK_EQ(oacc.finish().servedModel, std::string("gpt-x"));
    OpenAiStreamAcc silent;
    silent.feed(json::parse(R"({"choices":[{"delta":{"content":"Hi"}}]})").value);
    CHECK(silent.finish().servedModel.empty());  // unreported stays unverified
    // Anthropic: message_start carries the model.
    AnthropicStreamAcc aacc;
    aacc.feed(json::parse(R"({"type":"message_start","message":{"model":"claude-z","usage":{}}})").value);
    aacc.feed(json::parse(R"({"type":"message_stop"})").value);
    CHECK_EQ(aacc.finish().servedModel, std::string("claude-z"));
    // Codex: the completed response carries the model.
    CodexStreamAcc cacc;
    cacc.feed(json::parse(R"({"type":"response.completed","response":{"model":"codex-w","usage":{}}})").value);
    CHECK_EQ(cacc.finish().servedModel, std::string("codex-w"));
    // Non-streaming parsers report it too.
    auto po = parseOpenAiResponse(json::parse(R"({"model":"gpt-x","choices":[{"message":{"content":"Hi"}}]})").value);
    CHECK(po.ok && po.value.servedModel == "gpt-x");
    auto pa = parseAnthropicResponse(json::parse(R"({"model":"claude-z","content":[]})").value);
    CHECK(pa.ok && pa.value.servedModel == "claude-z");
    return "";
}

TEST(provider_Tool_Args_Repair_And_Stream_Merge) {
    CHECK_EQ(repairToolArgs(""), std::string("{}"));
    CHECK_EQ(repairToolArgs(R"({"a":1})"), std::string(R"({"a":1})"));
    CHECK_EQ(repairToolArgs(R"("{\"a\":1}")"), std::string(R"({"a":1})"));
    CHECK_EQ(repairToolArgs("```json\n{\"a\":\"x\ny\"}\n```"), std::string("{\"a\":\"x\\ny\"}"));
    std::string why;
    CHECK(repairToolArgs(R"({"a":"cut)", &why).empty() && why.find("cut off") != std::string::npos);
    CHECK(repairToolArgs(R"({"a":1}{"b":2})", &why).empty() && why.find("glued") != std::string::npos);
    // Resent id/name chunks and two calls sharing one index stay separate.
    OpenAiStreamAcc acc;
    for (const char* chunk : {
             R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"c1","function":{"name":"read","arguments":"{\"path\""}}]}}]})",
             R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"c1","function":{"name":"read","arguments":":\"a\"}"}}]}}]})",
             R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"c2","function":{"name":"bash","arguments":"{\"command\":\"ls\"}"}}]}}]})"}) {
        auto v = json::parse(chunk);
        CHECK(v.ok);
        acc.feed(v.value);
    }
    auto r = acc.finish();
    CHECK_EQ(r.calls.size(), (size_t)2);
    CHECK_EQ(r.calls[0].id + r.calls[0].name + r.calls[0].argsJson, std::string(R"(c1read{"path":"a"})"));
    CHECK_EQ(r.calls[1].id + r.calls[1].name + r.calls[1].argsJson, std::string(R"(c2bash{"command":"ls"})"));
    return "";
}
