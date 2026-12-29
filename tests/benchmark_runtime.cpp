// Offline runtime measurements. Provider requests below are deterministic fixtures.
#include <algorithm>
#include <chrono>
#include <iostream>

#include "agent.h"
#include "config.h"
#include "provider.h"
#include "sandbox.h"
#include "session.h"
#include "mini.h"

using namespace pocket;

// Match the transport's frozen system prefix as well as messages/tool schemas.
std::string fixtureWire(const ChatRequest& req) {
    auto body = buildOpenAiBody(req);
    if (!req.system.empty()) {
        auto messages = body.at("messages").asArr();
        messages.insert(messages.begin(), json::Object{{"role", "system"}, {"content", req.system}});
        body.asObj()["messages"] = std::move(messages);
    }
    return json::stringify(body);
}

int main() {
    std::string home = test::makeTempDir("pocket-runtime-bench");
    if (home.empty()) return 1;
    test::HomeGuard isolated(home);
    struct Cleanup { std::string path; ~Cleanup() { test::rmRf(path); } } cleanup{home};
    auto elapsedUs = [](auto start) {
        return (long)std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count();
    };
    json::Object report{{"measurement", "offline fixtures; no live provider latency or billed-token claim"}};
    {
        const std::string stream = "data: " + std::string(1u << 20, 'x') + "\r\n\r\n";
        std::string carry, decoded;
        auto start = std::chrono::steady_clock::now();
        for (size_t i = 0; i < stream.size(); i += 31)
            for (auto& event : sseSplit(std::string_view(stream).substr(i, 31), carry)) decoded += event;
        report["fragmented_sse"] = json::Object{{"input_bytes", (long)stream.size()}, {"chunk_bytes", 31},
            {"elapsed_us", elapsedUs(start)}, {"correct", decoded == std::string(1u << 20, 'x') && carry.empty()}};
    }
    {
        // A long conversation is written once per request and read back from
        // every saved session: mostly plain text, some of it escaped.
        std::string text;
        while (text.size() < (1u << 20)) text += "\tif (value == \"x\") return parse(line, column);  // ordinary source text\n";
        const json::Value message = json::Object{{"role", "tool"}, {"content", text}};
        std::string wire;
        long written = 1L << 40, readBack = written;
        bool same = true;
        for (int i = 0; i < 9; ++i) {  // the fastest of a few: the rest is the machine
            auto start = std::chrono::steady_clock::now();
            wire = json::stringify(message);
            written = std::min(written, elapsedUs(start));
            start = std::chrono::steady_clock::now();
            auto parsed = json::parse(wire);
            readBack = std::min(readBack, elapsedUs(start));
            same &= parsed.ok && parsed.value.at("content").asStr() == text;
        }
        report["wire_json"] = json::Object{{"text_bytes", (long)text.size()}, {"wire_bytes", (long)wire.size()},
            {"stringify_us", written}, {"parse_us", readBack}, {"correct", same}};
    }
    {
        AgentOpts opts;
        opts.model = resolveModel(defaultConfig(), "glm").value;
        opts.model.context = 4000000;
        opts.workingContextTokens = 0;
        opts.request = [](const ChatRequest&, const ChatCallbacks&) {
            ChatResponse r;
            r.text = "Evidence recorded.";
            r.replay = json::Object{{"opaque", std::string(8192, 'x')}};
            return Result<ChatResponse>::Ok(r);
        };
        Agent agent(opts);
        for (int i = 0; i < 48; ++i)
            if (!agent.runTurn("Observe fixture " + std::to_string(i)).empty()) return 1;
        long expected = estTokens(agent.systemPrompt());
        for (const auto& m : agent.messages()) {
            expected += estTokens(m.content) + 24 + (long)m.images.size() * kImageEstTokens;
            for (const auto& call : m.toolCalls) expected += estTokens(call.argsJson) + 16;
            if (!m.replay.isNull()) expected += estTokens(json::stringify(m.replay));
        }
        for (const auto& tool : nativeToolDefs()) expected += estTokens(tool.description) + estTokens(tool.paramsJson);
        long sum = 0;
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 2000; ++i) sum += agent.contextUsed();
        report["context_queries"] = json::Object{{"queries", 2000}, {"messages", (long)agent.messageCount()},
            {"elapsed_us", elapsedUs(start)}, {"correct", sum == expected * 2000}, {"context_tokens", expected}};
    }
    {
        std::string ws = home + "/resume";
        if (!ensureDir(ws, 0700).ok || !atomicWriteFile(ws + "/evidence", std::string(20000, 'x')).ok) return 1;
        auto auth = authorityInit(ws, {}, {}, false);
        auto id = sessionCreate();
        if (!auth.ok || !id.ok) return 1;
        ToolEnv tools;
        tools.auth = &auth.value;
        tools.workspace = ws;
        AgentOpts opts;
        opts.model = resolveModel(defaultConfig(), "glm").value;
        opts.tools = &tools;
        opts.sessionId = id.value;
        int requests = 0;
        opts.request = [&](const ChatRequest&, const ChatCallbacks&) {
            ChatResponse r;
            int n = requests++;
            if (n < 8) r.calls = {{"r" + std::to_string(n), "read", json::stringify(
                json::Object{{"path", "evidence"}, {"limit", 100 + n}})}};
            else r.text = "Inspected the unchanged evidence.";
            return Result<ChatResponse>::Ok(r);
        };
        Agent live(opts);
        if (!live.runTurn("Inspect repeated evidence.").empty()) return 1;
        Agent resumed(opts);
        if (!resumed.restore(id.value).ok) return 1;
        auto wire = [&](const Agent& a) {
            ChatRequest req;
            req.model = opts.model;
            req.system = a.systemPrompt();
            req.messages = a.messages();
            req.tools = nativeToolDefs();
            return fixtureWire(req);
        };
        auto before = wire(live), after = wire(resumed);
        report["resume_context"] = json::Object{{"live_wire_bytes", (long)before.size()},
            {"resumed_wire_bytes", (long)after.size()}, {"wire_equal", before == after},
            {"live_context_tokens", live.contextUsed()}, {"resumed_context_tokens", resumed.contextUsed()}};
        authorityClose(auth.value);
    }
    {
        AgentOpts opts;
        opts.model = resolveModel(defaultConfig(), "glm").value;
        opts.autonomy = true;
        int requests = 0;
        long input = 0;
        opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
            input += estTokens(fixtureWire(req));
            ChatResponse r;
            int n = requests++;
            r.calls = {{"f" + std::to_string(n), "read", json::stringify(
                json::Object{{"path", "unavailable" + std::to_string(n % 2)}})}};
            return Result<ChatResponse>::Ok(r);
        };
        Agent agent(opts);
        auto error = agent.runTurn("Inspect the unavailable files and repair the issue.");
        report["alternating_failures"] = json::Object{{"requests", requests}, {"fixture_input_tokens", input},
            {"stopped", !error.empty()}, {"history_valid", validateHistory(agent.messages()).empty()}};
    }
    bool correct = report.at("fragmented_sse").at("correct").asBool() &&
        report.at("wire_json").at("correct").asBool() &&
        report.at("context_queries").at("correct").asBool() &&
        report.at("resume_context").at("wire_equal").asBool() &&
        report.at("alternating_failures").at("stopped").asBool() &&
        report.at("alternating_failures").at("history_valid").asBool() &&
        report.at("alternating_failures").at("requests").asInt() == 12;
    report["contracts_passed"] = correct;
    std::cout << json::stringify(report, true) << '\n';
    return correct ? 0 : 1;
}
