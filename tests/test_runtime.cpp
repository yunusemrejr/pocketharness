// Runtime regression contracts: replay, context accounting, bounded recovery,
// completion evidence, fragmented streams and exceptional process cleanup.
#include "mini.h"

#include <algorithm>
#include <dirent.h>
#include <pthread.h>
#include <random>
#include <signal.h>
#include <stdexcept>
#include <sys/wait.h>

#include "../src/agent.h"
#include "../src/config.h"
#include "../src/process.h"
#include "../src/session.h"

using namespace pocket;
using namespace pocket::test;

namespace {
struct Scratch {
    std::string path = makeTempDir("pocket-runtime-test");
    ~Scratch() { rmRf(path); }
};

long countedContext(const Agent& agent) {
    long expected = estTokens(agent.systemPrompt());
    for (const auto& m : agent.messages()) {
        expected += estTokens(m.content) + 24 + (long)m.images.size() * kImageEstTokens;
        for (const auto& call : m.toolCalls) expected += estTokens(call.argsJson) + 16;
        if (!m.replay.isNull()) expected += estTokens(json::stringify(m.replay));
    }
    for (const auto& tool : nativeToolDefs()) expected += estTokens(tool.description) + estTokens(tool.paramsJson);
    return expected;
}

ChatRequest historyRequest(const Agent& agent, const ResolvedModel& model) {
    ChatRequest req;
    req.model = model;
    req.system = agent.systemPrompt();
    req.sessionTag = agent.sessionTag();
    req.messages = agent.messages();
    req.tools = nativeToolDefs();
    return req;
}

int openFds() {
    DIR* dir = opendir("/proc/self/fd");
    if (!dir) return -1;
    int count = 0;
    while (auto* entry = readdir(dir)) if (entry->d_name[0] != '.') ++count;
    closedir(dir);
    return count;
}
}

TEST(runtime_Tool_Wire_Roundtrip_Includes_Empty_Results_And_Legacy_Logs) {
    SessionEvent event{"tool_result", "raw evidence", "c2", "read", "", true};
    CHECK(!sessionEventFromJson(sessionEventToJson(event)).toolWire);
    event.toolWire = "";
    auto empty = sessionEventFromJson(sessionEventToJson(event));
    CHECK(empty.toolWire && empty.toolWire->empty());
    event.toolWire = "[identical to the earlier result of call c1; tool executed again]";
    event.toolResultRef = "c1";
    auto restored = sessionEventFromJson(sessionEventToJson(event));
    CHECK_EQ(restored.toolWire, event.toolWire);
    CHECK_EQ(restored.toolResultRef, event.toolResultRef);
    CHECK_EQ(restored.text, event.text);
    return "";
}

TEST(runtime_Resume_Preserves_Distilled_Deduplicated_Wire_And_Compaction_Evidence) {
    Scratch scratch;
    HomeGuard hg(scratch.path);
    const std::string ws = scratch.path + "/ws";
    CHECK(ensureDir(ws, 0700).ok);
    auto auth = authorityInit(ws, {}, {}, false);
    CHECK(auth.ok);
    struct Close { Authority& auth; ~Close() { authorityClose(auth); } } close{auth.value};
    std::string evidence;
    for (int i = 0; i < 20; ++i) evidence += std::string(1000, 'a' + i % 20) + "\n";
    CHECK(atomicWriteFile(ws + "/evidence", evidence).ok);
    auto id = sessionCreate();
    CHECK(id.ok);
    ToolEnv tools;
    tools.workspace = ws;
    tools.auth = &auth.value;
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    opts.sessionId = id.value;
    opts.tools = &tools;
    int calls = 0, decisions = 0;
    opts.decide = [&](const json::Value&, const std::vector<Question>& questions, bool, double*) {
        ++decisions;
        std::map<std::string, double> result;
        for (const auto& q : questions) result[q.id] = 0;
        return result;
    };
    opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
        ChatResponse r;
        if (!req.stream) r.text = "The evidence was read and compared successfully.";
        else if (calls < 10) {
            int n = calls++;
            r.calls = {{"r" + std::to_string(n), "read", json::stringify(
                json::Object{{"path", "evidence"}, {"limit", 100 + n}})}};
        } else r.text = "Compared the repeated evidence.";
        return Result<ChatResponse>::Ok(r);
    };
    Agent live(opts);
    CHECK(live.runTurn("Compare repeated evidence.").empty());
    CHECK_EQ(decisions, 1);
    CHECK_EQ(live.stats().deduped, 9);
    std::string original;
    for (const auto& m : live.messages())
        if (m.role == "tool" && m.toolCallId == "r0") original = m.content;
    CHECK(original.find("distilled away") != std::string::npos);
    auto compare = [&](const Agent& a, const Agent& b) {
        auto left = historyRequest(a, opts.model), right = historyRequest(b, opts.model);
        return json::stringify(buildOpenAiBody(left)) == json::stringify(buildOpenAiBody(right)) &&
               json::stringify(buildAnthropicBody(left)) == json::stringify(buildAnthropicBody(right)) &&
               json::stringify(buildCodexBody(left)) == json::stringify(buildCodexBody(right));
    };
    Agent resumed(opts);
    CHECK(resumed.restore(id.value).ok);
    CHECK(compare(live, resumed));
    CHECK_EQ(live.contextUsed(), resumed.contextUsed());
    CHECK(live.compactNow().empty());
    CHECK_EQ(live.stats().compactions, 1);
    int kept = 0;
    for (const auto& m : live.messages()) if (m.role == "tool") {
        CHECK_EQ(m.content, original);  // the old anchor was removed; keep its exact evidence
        CHECK(m.toolResultRef.empty());
        ++kept;
    }
    CHECK(kept > 0);
    CHECK_EQ(live.contextUsed(), countedContext(live));
    Agent compacted(opts);
    CHECK(compacted.restore(id.value).ok);
    CHECK(compare(live, compacted));
    CHECK_EQ(live.contextUsed(), compacted.contextUsed());
    CHECK(validateHistory(compacted.messages()).empty());
    return "";
}

TEST(runtime_Reused_Call_ID_Does_Not_Reference_Shadowed_Evidence) {
    Scratch scratch;
    auto auth = authorityInit(scratch.path, {}, {}, false);
    CHECK(auth.ok);
    struct Close { Authority& auth; ~Close() { authorityClose(auth); } } close{auth.value};
    ToolEnv tools;
    tools.workspace = scratch.path;
    tools.auth = &auth.value;
    std::string evidence(20000, 'a');
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    opts.tools = &tools;
    int calls = 0;
    opts.request = [&](const ChatRequest&, const ChatCallbacks&) {
        ChatResponse r;
        int n = calls++;
        evidence[10000] = n == 1 ? 'b' : 'a';
        (void)atomicWriteFile(scratch.path + "/evidence", evidence);
        if (n < 3) r.calls = {{n < 2 ? "reused" : "new", "read", "{\"path\":\"evidence\"}"}};
        else r.text = "Compared the three observations.";
        return Result<ChatResponse>::Ok(r);
    };
    Agent agent(opts);
    CHECK(agent.runTurn("Compare the observations.").empty());
    CHECK_EQ(agent.stats().deduped, 0);
    CHECK(validateHistory(agent.messages()).empty());
    return "";
}

TEST(runtime_Context_Accounting_Tracks_Appends_Images_And_Compaction) {
    Scratch scratch;
    CHECK(atomicWriteFile(scratch.path + "/pixel.png", std::string("\x89PNG\r\n\x1a\n", 8)).ok);
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    int calls = 0;
    opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
        ChatResponse r;
        r.text = req.stream ? "Observed attachment " + std::to_string(calls++) : "Summarized the inspected attachments.";
        r.replay = json::Object{{"opaque", std::string(1000 + calls, 'x')}};
        return Result<ChatResponse>::Ok(r);
    };
    Agent agent(opts);
    for (int i = 0; i < 14; ++i) {
        CHECK(agent.attachImage(scratch.path + "/pixel.png").empty());
        CHECK(agent.runTurn("Inspect attachment " + std::to_string(i)).empty());
        for (int n = 0; n < 3; ++n) CHECK_EQ(agent.contextUsed(), countedContext(agent));
    }
    CHECK(agent.compactNow().empty());
    CHECK_EQ(agent.contextUsed(), countedContext(agent));
    agent.setModel(opts.model, "high");
    CHECK_EQ(agent.contextUsed(), countedContext(agent));
    return "";
}

TEST(runtime_Alternating_Failures_Stop_After_One_Strategy_Correction) {
    auto id = sessionCreate();
    CHECK(id.ok);
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    opts.sessionId = id.value;
    opts.autonomy = true;
    int calls = 0;
    opts.request = [&](const ChatRequest&, const ChatCallbacks&) {
        ChatResponse r;
        int n = calls++;
        r.calls = {{"c" + std::to_string(n), "read", json::stringify(
            json::Object{{"path", "unavailable" + std::to_string(n % 2)}})}};
        return Result<ChatResponse>::Ok(r);
    };
    Agent agent(opts);
    CHECK(agent.runTurn("Inspect the unavailable files.").find("twelve tool rounds") != std::string::npos);
    CHECK_EQ(calls, 12);
    int corrections = 0;
    for (const auto& m : agent.messages()) if (startsWith(m.content, "[overseer] No new successful evidence")) ++corrections;
    CHECK_EQ(corrections, 1);
    CHECK_EQ(sessionLoadMeta(id.value).value.lastStopReason, std::string("no_progress"));
    CHECK(validateHistory(agent.messages()).empty());
    return "";
}

TEST(runtime_New_Successful_Evidence_Renews_The_Recovery_Window) {
    Scratch scratch;
    auto auth = authorityInit(scratch.path, {}, {}, false);
    CHECK(auth.ok);
    struct Close { Authority& auth; ~Close() { authorityClose(auth); } } close{auth.value};
    for (int i = 0; i < 4; ++i)
        CHECK(atomicWriteFile(scratch.path + "/evidence" + std::to_string(i), "Observed new successful evidence " + std::to_string(i)).ok);
    ToolEnv tools;
    tools.workspace = scratch.path;
    tools.auth = &auth.value;
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    opts.autonomy = true;
    opts.tools = &tools;
    int calls = 0;
    opts.request = [&](const ChatRequest&, const ChatCallbacks&) {
        ChatResponse r;
        int n = calls++;
        std::string path = n % 6 == 5 ? "evidence" + std::to_string(n / 6) : "missing" + std::to_string(n % 2);
        if (n < 20) r.calls = {{"c" + std::to_string(n), "read", json::stringify(json::Object{{"path", path}})}};
        else r.text = "Inspected the available evidence.";
        return Result<ChatResponse>::Ok(r);
    };
    Agent agent(opts);
    CHECK(agent.runTurn("Inspect available evidence.").empty());
    CHECK_EQ(calls, 21);
    CHECK(validateHistory(agent.messages()).empty());
    return "";
}

TEST(runtime_Goal_Cannot_Audit_Away_Unresolved_Verification_Or_Review) {
    for (const std::string mode : {"unverified", "failed-check", "rejected", "unavailable"}) {
        Scratch scratch;
        HomeGuard hg(scratch.path);
        auto auth = authorityInit(scratch.path, {}, {}, false);
        CHECK(auth.ok);
        struct Close { Authority& auth; ~Close() { authorityClose(auth); } } close{auth.value};
        auto id = sessionCreate();
        CHECK(id.ok);
        ToolEnv tools;
        tools.workspace = scratch.path;
        tools.auth = &auth.value;
        tools.unsafe = true;
        AgentOpts opts;
        opts.model = resolveModel(defaultConfig(), "glm").value;
        opts.reviewers = {opts.model};
        opts.sessionId = id.value;
        opts.tools = &tools;
        int work = 0, audits = 0;
        bool repaired = false;
        opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
            ChatResponse r;
            if (req.system.find("planning council") != std::string::npos) r.text = "INTENT: implement and verify the change.";
            else if (req.system.find("strict senior reviewer") != std::string::npos) {
                if (!repaired && mode == "unavailable") return Result<ChatResponse>::Err("review provider unavailable");
                r.text = !repaired && mode == "rejected" ? "The implementation is incorrect; repair it and verify." : "LGTM";
            } else if (req.system.find("You audit an autonomous agent") != std::string::npos) { ++audits; r.text = "DONE"; }
            else {
                int n = work++;
                if (n == 0 && !repaired) r.calls = {{"write", "write", "{\"path\":\"title.txt\",\"content\":\"Requested title\\n\"}"}};
                else if ((n == 1 && mode != "unverified") || (n == 0 && repaired))
                    r.calls = {{"verify" + std::to_string(n), "bash", json::stringify(json::Object{
                        {"command", !repaired && mode == "failed-check" ? "test -e missing-file" : "test -s title.txt"}})}};
                else r.text = "The requested title is implemented.";
            }
            return Result<ChatResponse>::Ok(r);
        };
        Agent agent(opts);
        CHECK(!agent.runGoal("Implement the title change and verify it").empty());
        CHECK(agent.goalPaused());
        CHECK_EQ(audits, 0);  // even an auditor that always says DONE must not get a vote
        auto checkpoint = sessionLoadMeta(id.value);
        CHECK(checkpoint.ok && checkpoint.value.lastStopReason == "incomplete");
        CHECK_EQ(checkpoint.value.pendingVerification, mode == "unverified" || mode == "failed-check");
        CHECK(!checkpoint.value.pendingChangedFiles.empty());
        // A fresh process cannot forget those checks and complete by answering.
        ToolEnv freshTools;
        freshTools.workspace = scratch.path;
        freshTools.auth = &auth.value;
        freshTools.unsafe = true;
        opts.tools = &freshTools;
        Agent resumed(opts);
        CHECK(resumed.restore(id.value).ok);
        CHECK_EQ(freshTools.changedFiles, checkpoint.value.pendingChangedFiles);
        CHECK(!resumed.resumeGoal().empty());
        CHECK(resumed.goalPaused() && audits == 0);  // answering again cannot erase the outstanding checks
        repaired = true;
        work = 0;
        CHECK(resumed.resumeGoal("Verify the implementation and resolve the review.").empty());
        CHECK(resumed.goalStatus() == GoalStatus::Completed);
        CHECK_EQ(audits, 1);
        CHECK(sessionLoadMeta(id.value).value.pendingChangedFiles.empty());
    }
    return "";
}

TEST(runtime_Pending_Goal_Checkpoints_Reject_Invalid_Data) {
    auto id = sessionCreate();
    CHECK(id.ok);
    SessionMeta m;
    m.pendingVerification = true;
    m.pendingChangedFiles = {"src/main.cpp", "a b.txt"};
    CHECK(sessionSaveMeta(id.value, m).ok);
    auto restored = sessionLoadMeta(id.value);
    CHECK(restored.ok && restored.value.pendingVerification);
    CHECK_EQ(restored.value.pendingChangedFiles, m.pendingChangedFiles);
    m.pendingChangedFiles.push_back(std::string("bad\0path", 8));
    CHECK(!sessionSaveMeta(id.value, m).ok);
    CHECK_EQ(sessionLoadMeta(id.value).value.pendingChangedFiles, restored.value.pendingChangedFiles);
    for (const char* bad : {"{\"pending_verification\":\"yes\"}", "{\"pending_changed_files\":42}",
                            "{\"pending_changed_files\":[null]}", "{\"pending_changed_files\":[\"\"]}"}) {
        CHECK(atomicWriteFile(sessionDir() + "/" + id.value + ".meta.json", bad, 0600).ok);
        CHECK(!sessionLoadMeta(id.value).ok);
    }
    return "";
}

TEST(runtime_Failing_NoMatch_Goal_Hook_Prevents_Certification) {
    Scratch scratch;
    auto auth = authorityInit(scratch.path, {}, {}, false);
    CHECK(auth.ok);
    struct Close { Authority& auth; ~Close() { authorityClose(auth); } } close{auth.value};
    ToolEnv tools;
    tools.workspace = scratch.path;
    tools.auth = &auth.value;
    tools.unsafe = true;
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    opts.tools = &tools;
    opts.goalHooks = {"test -s missing-marker"};
    int audits = 0;
    opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
        ChatResponse r;
        if (req.system.find("You audit an autonomous agent") != std::string::npos) { ++audits; r.text = "DONE"; }
        else r.text = "The marker was verified.";
        return Result<ChatResponse>::Ok(r);
    };
    Agent agent(opts);
    CHECK(!agent.runGoal("Verify the required marker", 2).empty());
    CHECK(agent.goalPaused() && audits == 0);
    return "";
}

TEST(runtime_Sse_Fragmentation_Is_Independent_Of_Chunk_Boundaries) {
    const std::string stream = "\r\n: keepalive\r\n\r\nevent: message\r\ndata: first\r\ndata:second\r\n\r\n"
                               "data:\n\ndata: third\n\ndata: [DONE]\n\npartial";
    std::string tail;
    const auto expected = sseSplit(stream, tail);
    CHECK_EQ(expected, (std::vector<std::string>{"first\nsecond", "", "third", "[DONE]"}));
    std::mt19937 random(19);
    for (size_t size = 1; size <= 32; ++size) {
        std::string carry;
        std::vector<std::string> actual;
        for (size_t i = 0; i < stream.size();) {
            size_t count = std::min(stream.size() - i, size == 32 ? 1 + random() % 47 : size);
            auto part = sseSplit(std::string_view(stream).substr(i, count), carry);
            actual.insert(actual.end(), part.begin(), part.end());
            i += count;
        }
        CHECK_EQ(actual, expected);
        CHECK_EQ(carry, tail);
    }
    return "";
}

TEST(runtime_Sse_Large_Event_Parses_Once_When_Completed) {
    std::string payload(262144, 'x'), carry;
    auto stream = "data: " + payload + "\r\n\r\n";
    std::vector<std::string> actual;
    for (size_t i = 0; i < stream.size(); i += 7) {
        auto part = sseSplit(std::string_view(stream).substr(i, 7), carry);
        actual.insert(actual.end(), part.begin(), part.end());
    }
    CHECK_EQ(actual, std::vector<std::string>{payload});
    CHECK(carry.empty());
    return "";
}

TEST(runtime_Throwing_Stream_Callback_Reaps_Process_And_Restores_Resources) {
    sigset_t before, after;
    CHECK(pthread_sigmask(SIG_SETMASK, nullptr, &before) == 0);
    int fds = openFds();
    CHECK(fds >= 0);
    pid_t child = -1;
    SpawnOpts opts;
    opts.exe = "/bin/sh";
    opts.argv = {"sh", "-c", "printf '%s\\n' \"$$\"; sleep 30"};
    opts.timeoutMs = 2000;
    opts.onChunk = [&](std::string_view text, bool err) {
        if (err) return;
        child = (pid_t)std::stol(std::string(text));
        throw std::runtime_error("callback failed");
    };
    bool threw = false;
    auto start = nowMs();
    try { (void)spawn(opts); }
    catch (const std::runtime_error& error) { threw = std::string(error.what()) == "callback failed"; }
    CHECK(threw && child > 0 && nowMs() - start < 2000);
    CHECK_EQ(openFds(), fds);
    CHECK(pthread_sigmask(SIG_SETMASK, nullptr, &after) == 0);
    CHECK_EQ(sigismember(&before, SIGPIPE), sigismember(&after, SIGPIPE));
    int status;
    CHECK(waitpid(child, &status, WNOHANG) == -1 && errno == ECHILD);
    CHECK(kill(child, 0) == -1 && errno == ESRCH);
    opts.onChunk = {};
    opts.argv = {"sh", "-c", "printf alive"};
    auto result = spawn(opts);
    CHECK(result.ok && result.out == "alive");
    return "";
}
