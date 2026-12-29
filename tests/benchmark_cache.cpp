// How much of its prompts a session can read from a provider's prompt cache.
// A scripted model works through the same instructions against simulated
// caches, so a change that spoils the cached prefix shows up as a number.
// Offline and deterministic: it measures the requests pocket builds, not what
// a particular provider stores or charges.
#include <algorithm>
#include <cmath>
#include <iostream>
#include <mutex>
#include <set>

#include "agent.h"
#include "config.h"
#include "mini.h"
#include "provider.h"
#include "sandbox.h"

using namespace pocket;

namespace {

enum class Kind {
    Automatic,  // any prefix seen before
    PerEffort,  // the same, filed under the reasoning level (OpenAI)
    Marked,     // only what cache_control marks, up to 20 blocks back (Claude)
};
constexpr long kMinTokens = 1024;
long tokens(size_t bytes) { return (long)(bytes / 4); }

struct Totals {
    long requests = 0, prompt = 0, hit = 0, written = 0, output = 0;
    // Relative prices: input 1, cached 0.1, stored 1.25 where storing costs
    // extra, output 5.
    double cost(Kind k) const {
        return (double)(prompt - hit - written) + 0.1 * (double)hit + (k == Kind::Marked ? 1.25 : 1) * (double)written + 5.0 * (double)output;
    }
};

struct Provider {
    Kind kind;
    Totals totals{};
    std::vector<std::pair<std::string, std::string>> prompts{};  // effort, text
    std::set<std::pair<std::string, std::string>> marked{};

    void serve(const json::Value& body, ChatResponse& r) {
        // The prompt as the provider sees it: tools, system, then messages,
        // and which blocks end in a marker.
        std::vector<std::pair<std::string, bool>> blocks;
        auto add = [&](const std::string& kindOf, json::Value v) {
            const bool mark = v.has("cache_control");
            if (mark) v.asObj().erase("cache_control");
            blocks.emplace_back(kindOf + json::stringify(v), mark);
        };
        auto addContent = [&](const std::string& kindOf, const json::Value& content) {
            if (content.isArr()) for (const auto& part : content.asArr()) add(kindOf, part);
            else add(kindOf, json::Object{{"type", "text"}, {"text", content}});
        };
        for (const auto& tool : body.at("tools").asArr()) add("tool", tool);
        if (body.has("system")) addContent("system", body.at("system"));
        for (const auto& m : body.at("messages").asArr()) {
            json::Object rest = m.asObj();
            rest.erase("content");
            addContent(json::stringify(rest), m.at("content"));
        }
        std::string effort;
        for (const auto* v : {&body.at("reasoning_effort"), &body.at("reasoning").at("effort"), &body.at("output_config").at("effort")})
            if (v->isStr()) effort = v->asStr();
        if (kind == Kind::Automatic) effort.clear();

        std::string text;
        std::vector<size_t> ends;
        for (const auto& block : blocks) { text += block.first; ends.push_back(text.size()); }
        long hit = 0, written = 0;
        if (kind != Kind::Marked) {
            for (const auto& [level, seen] : prompts) {
                if (level != effort) continue;
                size_t same = 0;
                const size_t most = std::min(seen.size(), text.size());
                while (same + 512 <= most && seen.compare(same, 512, text, same, 512) == 0) same += 512;
                hit = std::max(hit, tokens(same));
            }
            if (hit < kMinTokens) hit = 0;
            prompts.emplace_back(effort, text);
        } else {
            std::vector<size_t> marks;
            for (size_t i = 0; i < blocks.size(); ++i) if (blocks[i].second) marks.push_back(i);
            if (body.has("cache_control")) marks.push_back(blocks.size() - 1);
            for (size_t i : marks)
                for (size_t back = 0; back <= 20 && back <= i; ++back)
                    if (marked.count({effort, text.substr(0, ends[i - back])})) { hit = std::max(hit, tokens(ends[i - back])); break; }
            for (size_t i : marks)
                if (tokens(ends[i]) >= kMinTokens && marked.insert({effort, text.substr(0, ends[i])}).second)
                    written = std::max(written, tokens(ends[i]) - hit);
        }
        r.inTokens = tokens(text.size());
        r.cacheHit = hit;
        r.outTokens = tokens(r.text.size()) + (r.calls.empty() ? 0 : 20 + tokens(r.calls[0].argsJson.size())) +
                      (effort == "low" ? 150 : effort == "medium" ? 400 : 900);
        ++totals.requests;
        totals.prompt += r.inTokens;
        totals.hit += hit;
        totals.written += written;
        totals.output += r.outTokens;
    }
};

// Per instruction the scripted model reads six files, writes one and checks it.
ChatResponse scripted(const ChatRequest& req, long id) {
    std::string last;
    int calls = 0, since = 0;
    for (const auto& m : req.messages) {
        calls += (int)m.toolCalls.size();
        since += (int)m.toolCalls.size();
        if (m.role != "user") continue;
        last = m.content;
        if (!startsWith(last, "[harness") && !startsWith(last, "[overseer")) since = 0;
    }
    ChatResponse r;
    auto call = [&](const std::string& tool, json::Object args) { r.calls = {{"call_" + std::to_string(id), tool, json::stringify(args)}}; };
    auto repeat = [](const std::string& s, int n) { std::string out; while (n-- > 0) out += s; return out; };
    const std::string file = "out" + std::to_string(calls - (since == 7)) + ".txt";
    const bool twin = last.find("You are instance") != std::string::npos, spent = last.find("Evidence budget spent") != std::string::npos;
    if (last.find("Summarize the work log") != std::string::npos) r.text = repeat("Goal, findings, files changed, next steps. ", 40);
    else if (startsWith(last, "Instance A analysis")) r.text = repeat("Plan: read, change, verify. ", 20);
    else if ((twin && since >= 2) || spent) r.text = repeat("Understanding, plan, risks. ", 30);
    else if (since < 6) call("read", {{"path", "f" + std::to_string(calls % 40) + ".txt"}});
    else if (since == 6) call("write", {{"path", file}, {"content", repeat("result " + std::to_string(calls) + "\n", 40)}});
    else if (since == 7) call("bash", {{"command", "make -n -f /dev/null check; test -s " + file}});
    else r.text = "The change is implemented and verified by the command above.";
    return r;
}

struct Scenario {
    const char* name;
    Kind kind;
    const char *provider, *protocol, *url, *model;
    bool twin;
    int turns;
    long workingContext;
    double least;  // hit rate below which a change has broken something
};

}  // namespace

int main() {
    const char* router = "https://openrouter.ai/api/v1";
    const char* claude = "claude-opus-4-8";
    const std::vector<Scenario> scenarios = {
        {"claude_openrouter", Kind::Marked, "openrouter", "openai", router, "anthropic/claude-opus-4.8", false, 6, 0, .88},
        {"claude_openrouter_double", Kind::Marked, "openrouter", "openai", router, "anthropic/claude-opus-4.8", true, 6, 0, .86},
        {"claude_openrouter_compaction", Kind::Marked, "openrouter", "openai", router, "anthropic/claude-opus-4.8", false, 10, 24000, .80},
        {"claude", Kind::Marked, "anthropic", "anthropic", "https://api.anthropic.com/v1", claude, false, 6, 0, .94},
        {"claude_double", Kind::Marked, "anthropic", "anthropic", "https://api.anthropic.com/v1", claude, true, 6, 0, .93},
        {"claude_compaction", Kind::Marked, "anthropic", "anthropic", "https://api.anthropic.com/v1", claude, false, 10, 24000, .90},
        {"per_effort", Kind::PerEffort, "openai", "openai", "https://api.openai.com/v1", "gpt-5.5", false, 6, 0, .87},
        {"per_effort_double", Kind::PerEffort, "openai", "openai", "https://api.openai.com/v1", "gpt-5.5", true, 6, 0, .89},
        {"per_effort_compaction", Kind::PerEffort, "openai", "openai", "https://api.openai.com/v1", "gpt-5.5", false, 10, 24000, .80},
        {"automatic", Kind::Automatic, "gateway", "openai", "https://gateway.example/v1", "model", false, 6, 0, .93},
        {"automatic_double", Kind::Automatic, "gateway", "openai", "https://gateway.example/v1", "model", true, 6, 0, .93},
        {"automatic_compaction", Kind::Automatic, "gateway", "openai", "https://gateway.example/v1", "model", false, 10, 24000, .90},
    };
    json::Object report{{"measurement", "simulated caches and a scripted model; no provider was contacted"}};
    bool correct = true;
    for (const auto& s : scenarios) {
        std::string home = test::makeTempDir("pocket-cache-bench");
        if (home.empty()) return 1;
        test::HomeGuard isolated(home);
        struct Cleanup { std::string path; ~Cleanup() { test::rmRf(path); } } cleanup{home};
        const std::string ws = home + "/work";
        if (!ensureDir(ws, 0700).ok || !ensureDir(home + "/tmp/home", 0700).ok) return 1;
        for (int i = 0; i < 40; ++i) {
            std::string text;
            for (int k = 0; k < 110; ++k)
                text += "line " + std::to_string(k) + " of file " + std::to_string(i) + ": some ordinary source text\n";
            if (!atomicWriteFile(ws + "/f" + std::to_string(i) + ".txt", text).ok) return 1;
        }
        auto auth = authorityInit(ws, {}, {}, false);
        if (!auth.ok) return 1;
        Config cfg = defaultConfig();
        ToolEnv tools;
        tools.auth = &auth.value;
        tools.cfg = &cfg;
        tools.workspace = auth.value.workspace;
        tools.sessionTmp = home + "/tmp";
        tools.sandboxHome = home + "/tmp/home";
        Provider provider{s.kind};
        AgentOpts opts;
        opts.model.provider.name = s.provider;
        opts.model.provider.protocol = s.protocol;
        opts.model.provider.baseUrl = s.url;
        opts.model.model = s.model;
        opts.model.spec = std::string(s.provider) + ":" + s.model;
        opts.model.context = 400000;
        opts.thinking = "adaptive";
        opts.tools = &tools;
        opts.workingContextTokens = s.workingContext;
        std::mutex one;  // the twin streams of /double arrive at the same time
        opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
            std::lock_guard<std::mutex> lock(one);
            ChatResponse r = scripted(req, provider.totals.requests);
            auto withSystem = [](const auto& request) {
                if constexpr (requires { buildOpenAiBody(request, true); }) return buildOpenAiBody(request, true);
                else {  // before the system prompt moved into the builder
                    auto body = buildOpenAiBody(request);
                    auto& messages = body.asObj()["messages"].asArr();
                    messages.insert(messages.begin(), json::Object{{"role", "system"}, {"content", request.system}});
                    return body;
                }
            };
            provider.serve(req.model.provider.protocol == "anthropic" ? buildAnthropicBody(req) : withSystem(req), r);
            return Result<ChatResponse>::Ok(std::move(r));
        };
        Agent agent(opts);
        if (s.twin && !agent.setDouble(true).empty()) return 1;
        bool finished = true;
        for (int i = 0; i < s.turns; ++i)
            finished &= agent.runTurn("Step " + std::to_string(i) + ": implement the next part of the parser change across "
                                      "the modules and verify it.").empty();
        const Totals& t = provider.totals;
        const double rate = (double)t.hit / (double)std::max(1L, t.prompt);
        const bool compacted = agent.stats().compactions > 0;
        const bool ok = finished && rate >= s.least && compacted == (s.workingContext > 0);
        correct &= ok;
        report[s.name] = json::Object{{"requests", t.requests}, {"prompt_tokens", t.prompt}, {"cached_tokens", t.hit},
            {"stored_tokens", t.written}, {"output_tokens", t.output}, {"compactions", agent.stats().compactions},
            {"hit_percent", std::round(rate * 1000) / 10}, {"relative_cost", std::round(t.cost(s.kind))}, {"correct", ok}};
        authorityClose(auth.value);
    }
    report["contracts_passed"] = correct;
    std::cout << json::stringify(report, true) << '\n';
    return correct ? 0 : 1;
}
