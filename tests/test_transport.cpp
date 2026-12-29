// Real curl + confined child + localhost HTTP fixtures. No API keys or model calls.
#include "mini.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <chrono>
#include <functional>
#include <limits>
#include <stdexcept>
#include "../src/brain.h"
#include "../src/oversee.h"
#include "../src/provider.h"

using namespace pocket;
using namespace pocket::test;

namespace {
struct LocalServer {
    int fd = -1;
    std::string url;
    std::vector<std::string> requests;
    std::thread worker;
    explicit LocalServer(std::vector<std::string> replies, int delayMs = 0,
                         std::function<void()> onRequest = {}) {
        fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr);
        if (fd < 0 || bind(fd, (sockaddr*)&addr, len) || listen(fd, 4) ||
            getsockname(fd, (sockaddr*)&addr, &len)) return;
        url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/v1";
        worker = std::thread([this, replies, delayMs, onRequest] {
            for (size_t i = 0; i < replies.size();) {
                const auto& reply = replies[i];
                pollfd wait{fd, POLLIN, 0};
                if (poll(&wait, 1, 7000) <= 0) return;
                int client = accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
                if (client < 0) return;
                timeval timeout{3, 0};
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                std::string request;
                char buf[65536];
                for (size_t whole = 0; whole == 0 || request.size() < whole;) {
                    ssize_t n = recv(client, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    request.append(buf, n);
                    size_t end = whole ? 0 : request.find("\r\n\r\n");
                    if (whole || end == std::string::npos) continue;
                    size_t key = toLower(request.substr(0, end)).find("content-length:");
                    whole = end + 4 + (key == std::string::npos ? 0 : strtoul(request.c_str() + key + 15, nullptr, 10));
                }
                if (request.empty()) { close(client); continue; }  // port-only health probes
                ++i;
                requests.push_back(request);
                if (onRequest) onRequest();
                if (delayMs) std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
                size_t sent = 0;
                while (sent < reply.size()) {
                    ssize_t n = send(client, reply.data() + sent, reply.size() - sent, MSG_NOSIGNAL);
                    if (n <= 0) break;
                    sent += n;
                }
                close(client);
            }
        });
    }
    void join() { if (worker.joinable()) worker.join(); }
    ~LocalServer() { if (fd >= 0) shutdown(fd, SHUT_RDWR); join(); if (fd >= 0) close(fd); }
};

std::string http(const std::string& body, int status = 200) {
    return "HTTP/1.1 " + std::to_string(status) + " Test\r\nContent-Type: text/event-stream\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

ChatRequest requestFor(const LocalServer& server) {
    ChatRequest req;
    req.model.provider = {"fixture", "openai", server.url, ""};
    req.model.model = "local-model";
    req.system = "stable system";
    req.messages = {{"user", "hello", {}, ""}};
    return req;
}
}  // namespace

TEST(transport_Stream_And_Nonstream_Fallback) {
    std::string dir = makeTempDir("pocket-http");
    HomeGuard hg(dir);
    CHECK(ensureDir(stateDir(), 0700).ok);
    std::string stream = "data: {\"choices\":[{\"delta\":{\"content\":\"hello\"}}]}\r\n\r\n"
                         "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"name\":\"read\",\"arguments\":\"{}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
                         "data: [DONE]";
    LocalServer server({http(stream), http(R"({"choices":[{"message":{"content":"plain"}}]})")});
    CHECK(!server.url.empty());
    std::string visible;
    ChatCallbacks cb;
    cb.onToken = [&](std::string_view token) { visible += token; };
    auto req = requestFor(server);
    auto r = chatRequest(req, cb);
    if (!r.ok) return r.error;
    CHECK(r.value.text == "hello" && visible == "hello" && r.value.calls.size() == 1);
    CHECK(!r.value.calls[0].id.empty());
    visible.clear();
    r = chatRequest(req, cb);
    CHECK(r.ok && r.value.text == "plain" && visible == "plain");
    server.join();
    CHECK(server.requests[0].find("stable system") != std::string::npos);
    CHECK(server.requests[0].find("Authorization:") == std::string::npos);
    rmRf(dir);
    return "";
}

TEST(transport_Throwing_Callback_Cleans_Private_Request_Staging) {
    std::string dir = makeTempDir("pocket-http-throw");
    HomeGuard hg(dir);
    const std::string stream = "data: {\"choices\":[{\"delta\":{\"content\":\"hello\"}}]}\n\n"
                               "data: [DONE]\n\n";
    LocalServer server({http(stream)});
    CHECK(!server.url.empty());
    auto req = requestFor(server);
    ChatCallbacks cb;
    cb.onToken = [](std::string_view) { throw std::runtime_error("stream failed"); };
    EnvGuard fakeKey("POCKET_FIXTURE_KEY", "fixture-only-credential");
    req.model.provider.keyEnv = "POCKET_FIXTURE_KEY";
    bool threw = false;
    try { (void)chatRequest(req, cb); }
    catch (const std::runtime_error& error) { threw = std::string(error.what()) == "stream failed"; }
    CHECK(threw);
    server.join();
    DIR* staged = opendir(stateDir().c_str());
    CHECK(staged);
    bool leaked = false;
    while (auto* entry = readdir(staged)) leaked |= startsWith(entry->d_name, "curl-");
    closedir(staged);
    CHECK(!leaked && server.requests.size() == 1);
    rmRf(dir);
    return "";
}

TEST(transport_Partial_And_Error_Streams_Fail_Closed) {
    std::string dir = makeTempDir("pocket-http-errors");
    HomeGuard hg(dir);
    CHECK(ensureDir(stateDir(), 0700).ok);
    LocalServer server({
        http("data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"name\":\"write\",\"arguments\":\"{}\"}}]}}]}\n\n"),
        http("data: {\"error\":{\"message\":\"Provider returned error\"}}\n\n"),
        http("data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n"),
        http("data: {\"choices\":[{\"delta\":{\"content\":\"partial\"},\"finish_reason\":\"length\"}]}\n\n"),
        http("data: {\"error\":{\"message\":\"invalid model id\"}}\n\n")});
    CHECK(!server.url.empty());
    auto req = requestFor(server);
    // Truncated tool stream and an in-band upstream error, both before any
    // visible token: retried transparently, and the third answer succeeds.
    auto r = chatRequest(req, {});
    CHECK(r.ok && r.value.text == "ok");
    // Visible output and deterministic in-band errors are never retried:
    // each fails on its own single request.
    for (int i = 0; i < 2; ++i) {
        r = chatRequest(req, {});
        CHECK(!r.ok);
        if (i == 1) CHECK(r.error.find("invalid model") != std::string::npos);
    }
    server.join();
    CHECK_EQ(server.requests.size(), (size_t)5);
    rmRf(dir);
    return "";
}

TEST(transport_Retry_And_Metadata_Use_Correct_Auth_Config) {
    std::string dir = makeTempDir("pocket-http-retry");
    HomeGuard hg(dir);
    EnvGuard key("POCKET_FIXTURE_KEY", "fixture-key");
    CHECK(ensureDir(stateDir(), 0700).ok);
    LocalServer server({http("rate limited", 429), http(R"({"choices":[{"message":{"content":"ok"}}]})"),
                        http(R"({"data":[{"id":"local-model","max_context_length":8192},{"id":"other","context_length":4096}]})")});
    CHECK(!server.url.empty());
    auto req = requestFor(server);
    req.model.provider.keyEnv = "POCKET_FIXTURE_KEY";
    int notices = 0;
    ChatCallbacks cb;
    cb.onNotice = [&](const std::string&) { ++notices; };
    auto r = chatRequest(req, cb);
    CHECK(r.ok && notices == 1);
    CHECK_EQ(fetchModelContext(req.model.provider, "local-model"), 8192L);
    CHECK_EQ(fetchModelContext(req.model.provider, "local-model"), 8192L);
    CHECK_EQ(fetchModelContext(req.model.provider, "other"), 4096L);
    server.join();
    CHECK_EQ(server.requests.size(), (size_t)3);
    CHECK(server.requests[2].find("GET /v1/models ") == 0);
    for (const auto& request : server.requests) CHECK(request.find("Authorization: Bearer fixture-key") != std::string::npos);
    rmRf(dir);
    return "";
}

TEST(transport_NonUtf8_Messages_Are_Repaired_For_Both_Protocols) {
    std::string dir = makeTempDir("pocket-http-unicode");
    HomeGuard hg(dir);
    CHECK(ensureDir(stateDir(), 0700).ok);
    LocalServer server({http(R"({"choices":[{"message":{"content":"ok"}}]})"),
                        http(R"({"content":[{"type":"text","text":"ok"}],"stop_reason":"end_turn"})")});
    CHECK(!server.url.empty());
    auto req = requestFor(server);
    req.messages[0].content = "İ Ç 😀 VER\xddLEN \xf0\x9f\x98";
    CHECK(chatRequest(req, {}).ok);
    req.model.provider.protocol = "anthropic";
    CHECK(chatRequest(req, {}).ok);
    server.join();
    CHECK_EQ(server.requests.size(), (size_t)2);
    for (const auto& request : server.requests) {
        CHECK(request.find("İ Ç 😀 VER\\ufffdLEN \\ufffd\\ufffd\\ufffd") != std::string::npos);
        CHECK(request.find('\xdd') == std::string::npos);
    }
    rmRf(dir);
    return "";
}

TEST(transport_Http_Creates_Staging_And_Escapes_Secret_Header) {
    std::string dir = makeTempDir("pocket-http-headers");
    HomeGuard hg(dir);
    LocalServer server({http("ok")});
    CHECK(!server.url.empty());
    auto r = httpRequest(server.url, "X-Secret: quote\"and\\slash", "", 1000);
    CHECK(r.ok && r.value == "ok");
    server.join();
    CHECK(server.requests[0].find("X-Secret: quote\"and\\slash") != std::string::npos);
    CHECK(!httpRequest(server.url, "X-Secret: key\nurl = http://elsewhere/", "", 1000).ok);
    rmRf(dir);
    return "";
}

TEST(transport_Provider_Headers_And_Query_Stay_Out_Of_Argv) {
    std::string dir = makeTempDir("pocket-http-private");
    HomeGuard hg(dir);
    EnvGuard key("POCKET_FIXTURE_KEY", "primary-secret"), extra("POCKET_FIXTURE_EXTRA", "second secret/+&");
    const std::string ok = http("data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n");
    // Whatever curl is running for this process while the request is in flight.
    std::string argv;
    LocalServer server({ok, http(R"({"data":[{"id":"local-model","context_length":4096}]})"), ok}, 0, [&] {
        DIR* proc = opendir("/proc");
        while (auto* e = proc ? readdir(proc) : nullptr) {
            auto cmd = readFileBounded("/proc/" + std::string(e->d_name) + "/cmdline", 1 << 16);
            if (cmd.ok && cmd.value.find("curl") != std::string::npos && cmd.value.find(dir) != std::string::npos) argv += cmd.value;
        }
        if (proc) closedir(proc);
    });
    auto req = requestFor(server);
    auto& p = req.model.provider;
    p.keyEnv = "POCKET_FIXTURE_KEY";
    p.headers = {{"X-Extra", "v-${POCKET_FIXTURE_EXTRA}"}, {"http-referer", ""}, {"Accept", "text/plain"}};
    p.query = {{"api-version", "2026-01-01"}, {"token", "${POCKET_FIXTURE_EXTRA}"}};
    p.sessionKey = "header:X-Affinity";
    req.sessionTag = "session-9";
    CHECK(chatRequest(req, {}).ok);
    CHECK(fetchModelContext(p, "local-model") == 4096);
    p.authHeader = "X-Custom-Key";
    CHECK(chatRequest(req, {}).ok);
    server.join();
    CHECK(!argv.empty());
    for (const char* secret : {"primary-secret", "second secret", "second%20secret", "api-version", "127.0.0.1"})
        if (argv.find(secret) != std::string::npos) return std::string("in argv: ") + secret;
    const std::string& chat = server.requests[0];
    CHECK(startsWith(chat, "POST /v1/chat/completions?api-version=2026-01-01&token=second%20secret%2F%2B%26 HTTP/"));
    CHECK(chat.find("Authorization: Bearer primary-secret\r\n") != std::string::npos);
    CHECK(chat.find("X-Extra: v-second secret/+&\r\n") != std::string::npos);
    CHECK(chat.find("X-Affinity: session-9\r\n") != std::string::npos);
    CHECK(chat.find("Accept: text/plain\r\n") != std::string::npos && chat.find("text/event-stream") == std::string::npos);
    CHECK(toLower(chat).find("referer") == std::string::npos);  // "" drops one of pocket's own
    CHECK(startsWith(server.requests[1], "GET /v1/models?api-version=2026-01-01&token="));
    CHECK(server.requests[2].find("X-Custom-Key: primary-secret\r\n") != std::string::npos);
    CHECK(server.requests[2].find("Authorization") == std::string::npos);
    // An unset reference is reported by name before anything is sent.
    p.headers = {{"X-Extra", "${POCKET_SURELY_UNSET_NAME}"}};
    auto r = chatRequest(req, {});
    CHECK(!r.ok && r.error.find("POCKET_SURELY_UNSET_NAME") != std::string::npos);
    rmRf(dir);
    return "";
}

TEST(transport_Large_Bodies_Are_Sent_Without_Waiting) {
    std::string dir = makeTempDir("pocket-http-expect");
    HomeGuard hg(dir);
    // The fixture never answers "100 Continue", like most model servers.
    LocalServer server({http("data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n")});
    auto req = requestFor(server);
    req.messages[0].content.assign(3 << 20, 'x');
    int64_t t0 = nowMs();
    CHECK(chatRequest(req, {}).ok);
    const int64_t took = nowMs() - t0;
    server.join();
    CHECK(toLower(server.requests[0].substr(0, 2000)).find("expect:") == std::string::npos);
    CHECK(took < 900);  // curl would hold the body back for a full second
    rmRf(dir);
    return "";
}

TEST(transport_Long_Streams_Are_Not_Cut_By_Their_Framing) {
    std::string dir = makeTempDir("pocket-http-long");
    HomeGuard hg(dir);
    // 9 MB of framing around a 60 kB answer, one broken emoji in the middle.
    std::string stream;
    const std::string pad(280, 'p');
    for (int i = 0; i < 30000; ++i)
        stream += "data: {\"id\":\"" + pad + "\",\"choices\":[{\"delta\":{\"content\":\"" +
                  std::string(i == 15000 ? "\\ud83d!" : "ab") + "\"}}]}\n\n";
    stream += "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";
    LocalServer server({http(stream)});
    auto r = chatRequest(requestFor(server), {});
    if (!r.ok) return r.error;
    CHECK(r.value.text.size() == 2 * 29999 + 4 && r.value.text.find("\xEF\xBF\xBD!") != std::string::npos);
    rmRf(dir);
    return "";
}

TEST(transport_Rejected_Reasoning_Is_Dropped_Not_Blamed_On_The_Model) {
    std::string dir = makeTempDir("pocket-http-replay");
    HomeGuard hg(dir);
    CHECK(ensureDir(stateDir(), 0700).ok);
    const std::string ok = "data: {\"type\":\"message_start\",\"message\":{\"model\":\"claude-opus-5-6\",\"usage\":{\"input_tokens\":5}}}\n\n"
                           "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
                           "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"fine\"}}\n\n"
                           "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":3}}\n\n"
                           "data: {\"type\":\"message_stop\"}\n\n";
    LocalServer server({http(R"({"type":"error","error":{"type":"invalid_request_error","message":"messages.1.content.0: Invalid `signature` in `thinking` block. The block is bound to a different conversation."}})", 400),
                        http(ok), http(ok)});
    auto req = requestFor(server);
    req.model.provider.protocol = "anthropic";
    req.model.model = "claude-opus-5-6";
    req.thinking = "medium";
    ChatMessage earlier{"assistant", "earlier answer", {}, ""};
    earlier.replay = json::Object{{"model", "fixture:claude-opus-5-6"},
                                  {"thinking", json::Array{json::Object{{"type", "thinking"}, {"thinking", ""}, {"signature", "bound"}}}}};
    req.messages = {{"user", "q", {}, ""}, earlier, {"user", "next", {}, ""}};
    auto r = chatRequest(req, {});
    if (!r.ok) return r.error;
    CHECK(r.value.text == "fine" && r.value.replayDropped);
    CHECK(brainQuirks("fixture:claude-opus-5-6").empty());  // nothing learned: the model is fine
    req.messages.erase(req.messages.begin() + 1);
    req.messages.erase(req.messages.begin());
    r = chatRequest(req, {});
    CHECK(r.ok && !r.value.replayDropped);
    server.join();
    CHECK(startsWith(server.requests[0], "POST /v1/messages HTTP/"));
    CHECK(server.requests[0].find("\"signature\":\"bound\"") != std::string::npos);
    CHECK(server.requests[1].find("bound") == std::string::npos && server.requests[1].find("earlier answer") != std::string::npos);
    CHECK(server.requests[1].find("\"adaptive\"") != std::string::npos);  // still thinking
    rmRf(dir);
    return "";
}

TEST(transport_Refusals_Name_The_Reason) {
    std::string dir = makeTempDir("pocket-http-refusal");
    HomeGuard hg(dir);
    LocalServer server({http(R"({"type":"message","model":"claude-opus-5-6","content":[],"stop_reason":"refusal",
        "stop_details":{"type":"refusal","category":"cyber","explanation":"declined by a safety classifier"},"usage":{"input_tokens":9,"output_tokens":0}})"),
        http("data: {\"choices\":[{\"delta\":{\"content\":\"\"},\"finish_reason\":\"content_filter\"}]}\n\ndata: [DONE]\n\n")});
    auto req = requestFor(server);
    req.model.provider.protocol = "anthropic";
    auto r = chatRequest(req, {});
    CHECK(!r.ok && r.error.find("declined") != std::string::npos);
    CHECK(r.error.find("cyber: declined by a safety classifier") != std::string::npos);
    req.model.provider.protocol = "openai";
    r = chatRequest(req, {});
    CHECK(!r.ok && r.error.find("declined") != std::string::npos);
    rmRf(dir);
    return "";
}

TEST(transport_Anthropic_Base_Works_With_And_Without_Version) {
    std::string dir = makeTempDir("pocket-http-version");
    HomeGuard hg(dir);
    const std::string answer = R"({"content":[{"type":"text","text":"ok"}],"stop_reason":"end_turn"})";
    LocalServer server({http(answer), http(answer), http(R"({"data":[]})"), http(answer)});
    auto req = requestFor(server);
    req.model.provider.protocol = "anthropic";
    const std::string root = server.url.substr(0, server.url.size() - 3);
    CHECK(chatRequest(req, {}).ok);
    req.model.provider.baseUrl = root + "/coding/";
    CHECK(chatRequest(req, {}).ok);
    (void)fetchModelsBody(req.model.provider, 2000);
    req.model.provider.baseUrl = root + "/anthropic/v1beta";
    CHECK(chatRequest(req, {}).ok);
    server.join();
    CHECK(startsWith(server.requests[0], "POST /v1/messages "));
    CHECK(startsWith(server.requests[1], "POST /coding/v1/messages ") && startsWith(server.requests[2], "GET /coding/v1/models "));
    CHECK(startsWith(server.requests[3], "POST /anthropic/v1beta/messages "));
    rmRf(dir);
    return "";
}

TEST(transport_Http_Cancellation_Stops_Active_Judge_Request) {
    std::string dir = makeTempDir("pocket-http-cancel");
    HomeGuard hg(dir);
    std::atomic<bool> cancel{false};
    std::atomic<int64_t> cancelledAt{0};
    LocalServer server({http("ok")}, 1200, [&] {
        cancelledAt.store(nowMs());
        cancel.store(true);
    });
    CHECK(!server.url.empty());
    auto r = httpRequest(server.url, "", "{}", 5000, {}, &cancel);
    const int64_t cancelTime = cancelledAt.load();
    CHECK(cancelTime > 0);
    CHECK(!r.ok && r.error == "cancelled" && nowMs() - cancelTime < 1000);
    server.join();
    CHECK(server.requests.size() == 1);
    CHECK(!httpRequest(server.url, "", "", 5000, {}, &cancel).ok);
    rmRf(dir);
    return "";
}

TEST(transport_Local_Judge_Fills_Batches_Caches_And_Isolates_Keys) {
    std::string dir = makeTempDir("pocket-local-judge");
    HomeGuard hg(dir);
    const std::string yes = R"({"completion_probabilities":[{"top_probs":[{"token":"yes","prob":0.8},{"token":"no","prob":0.2}]}]})";
    const std::string no = R"({"completion_probabilities":[{"top_probs":[{"token":"yes","prob":0.2},{"token":"no","prob":0.8}]}]})";
    LocalServer server({http(yes), http(no), http(yes), http(no), http(yes)});
    CHECK(!server.url.empty());
    Config cfg;
    cfg.jev = false;
    cfg.localLm.port = std::stoi(server.url.substr(server.url.find_last_of(':') + 1));
    std::vector<Question> qs{{"a", "Is it complete?"}, {"b", "Is it failing?"}};
    double cost = 0;
    auto answers = decide(cfg, json::Object{{"text", "All tests pass"}}, qs, false, &cost);
    CHECK(answers.size() == 2 && answers["a"] == 0.8 && answers["b"] == 0.2 && cost == 0);
    CHECK(decide(cfg, json::Object{{"text", "All tests pass"}}, qs, false, &cost) == answers);
    // Previously concatenation with a newline made these different inputs collide.
    CHECK(judgeYes(cfg, "A\nB", "C") == 0.8);
    CHECK(judgeYes(cfg, "A", "B\nC") == 0.2);
    double concurrent[2] = {-1, -1};
    std::thread first([&] { concurrent[0] = judgeYes(cfg, "Repeat?", "same input"); });
    std::thread second([&] { concurrent[1] = judgeYes(cfg, "Repeat?", "same input"); });
    first.join(); second.join();
    CHECK(concurrent[0] == 0.8 && concurrent[1] == 0.8);
    server.join();
    CHECK(server.requests.size() == 5);
    for (const auto& wire : server.requests) {
        auto body = json::parse(wire.substr(wire.find("\r\n\r\n") + 4));
        CHECK(body.ok && body.value.at("cache_prompt").asBool());
        CHECK(body.value.at("n_predict").asInt() == 2 && !body.value.at("grammar").asStr().empty());
    }
    std::atomic<bool> cancel{true};
    CHECK(decide(cfg, json::Object{{"text", "All tests pass"}}, qs, false, &cost, &cancel).empty());
    CHECK(judgeYes(cfg, "Repeat?", "same input", &cost, &cancel) < 0);
    rmRf(dir);
    return "";
}

TEST(transport_Usage_Observer_Counts_Failed_And_Retried_Attempts_Once) {
    std::string dir = makeTempDir("pocket-http-usage");
    HomeGuard hg(dir);
    LocalServer server({
        http("data: {\"error\":{\"message\":\"busy\"},\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":1,\"cost\":0.1}}\n\n", 429),
        http("data: {\"choices\":[{\"delta\":{\"content\":\"partial\"},\"finish_reason\":\"length\"}],\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":2,\"cost\":0.2}}"),
        http(R"({"choices":[{"message":{"content":"complete"}}],"usage":{"prompt_tokens":10,"completion_tokens":3,"cost":0.3}})")});
    CHECK(!server.url.empty());
    std::vector<ChatResponse> metered;
    ChatCallbacks cb;
    cb.onUsage = [&](const ChatResponse& usage) { metered.push_back(usage); };
    auto req = requestFor(server);
    auto first = chatRequest(req, cb);
    CHECK(!first.ok && first.error.find("output limit") != std::string::npos);
    CHECK(metered.size() == 2 && metered[0].cost == 0.1 && metered[1].cost == 0.2);
    auto second = chatRequest(req, cb);
    CHECK(second.ok && metered.size() == 3 && metered[2].cost == 0.3);
    for (size_t i = 0; i < metered.size(); ++i) {
        CHECK(metered[i].inTokens == 10 && metered[i].outTokens == (long)i + 1);
        CHECK(metered[i].text.empty() && metered[i].calls.empty());
    }
    server.join();
    CHECK(server.requests.size() == 3);
    rmRf(dir);
    return "";
}

TEST(transport_Metadata_Auth_Changes_Do_Not_Reuse_Failed_Catalog) {
    std::string dir = makeTempDir("pocket-http-catalog-auth");
    HomeGuard hg(dir);
    LocalServer server({http("missing authentication", 401),
                        http(R"({"data":[{"id":"local-model","context_length":16384}]})")});
    CHECK(!server.url.empty());
    auto req = requestFor(server);
    req.model.provider.keyEnv = "POCKET_METADATA_KEY";
    EnvGuard empty("POCKET_METADATA_KEY", "");
    CHECK(fetchModelContext(req.model.provider, "local-model") == -1);
    {
        EnvGuard auth("POCKET_METADATA_KEY", "new-credential");
        CHECK(fetchModelContext(req.model.provider, "local-model") == 16384);
        CHECK(fetchModelContext(req.model.provider, "local-model") == 16384);
    }
    server.join();
    CHECK(server.requests.size() == 2);
    rmRf(dir);
    return "";
}

TEST(transport_Local_Transcript_Judge_Cannot_Certify_Completion) {
    std::string dir = makeTempDir("pocket-local-transcript");
    HomeGuard hg(dir);
    LocalServer server({
        http(R"({"completion_probabilities":[{"probs":[{"tok_str":"yes","prob":1}]}]})"),
        http(R"({"completion_probabilities":[{"probs":[{"tok_str":"no","prob":1}]}]})")});
    CHECK(!server.url.empty());
    Config cfg;
    cfg.jev = false;
    cfg.localLm.port = std::stoi(server.url.substr(server.url.find_last_of(':') + 1));
    json::Value transcript = json::Object{
        {"input", json::Array{json::Object{{"role", "user"}, {"content", "Fix it"}}}},
        {"output", json::Object{{"role", "assistant"}, {"content", "Done"}}}};
    auto result = decide(cfg, transcript, {{"complete", "Is the work complete?"},
                                         {"review", "Does the work need review?"}}, true);
    CHECK(result.size() == 2 && result["complete"] == 0.8 && result["review"] == 0.2);
    server.join();
    CHECK(server.requests.size() == 2);
    rmRf(dir);
    return "";
}

TEST(transport_Judge_Activity_Distinguishes_Requests_And_Caches) {
    std::string dir = makeTempDir("pocket-judge-activity");
    HomeGuard hg(dir);
    const std::string answer = R"({"completion_probabilities":[{"probs":[{"tok_str":"yes","prob":1}]}]})";
    LocalServer server({http(answer), http(answer), http(answer)});
    CHECK(!server.url.empty());
    Config cfg;
    cfg.jev = false;
    cfg.localLm.port = std::stoi(server.url.substr(server.url.find_last_of(':') + 1));
    std::vector<std::string> notices;
    const auto thread = std::this_thread::get_id();
    bool sameThread = true;
    auto activity = [&](const std::string& notice) {
        sameThread &= std::this_thread::get_id() == thread;
        // Status reads use the judge mutex; callbacks must not hold it.
        (void)judgeStatus(cfg);
        notices.push_back(notice);
    };
    CHECK(judgeYes(cfg, "private-question-marker", "private-content-marker", nullptr, nullptr, activity) == 1);
    CHECK(notices == std::vector<std::string>({"judge: local LM preparing assessment",
                                             "judge: local LM ran successfully (1 answer)"}));
    notices.clear();
    CHECK(judgeYes(cfg, "private-question-marker", "private-content-marker", nullptr, nullptr, activity) == 1);
    CHECK(notices == std::vector<std::string>{"judge: local LM cached answers reused (1; no model request)"});
    notices.clear();
    const json::Value state = json::Object{{"task", "private-batch-marker"}};
    const std::vector<Question> questions{{"a", "First private question"}, {"b", "Second private question"}};
    CHECK(decide(cfg, state, questions, false, nullptr, nullptr, activity).size() == 2);
    CHECK(notices == std::vector<std::string>({"judge: Jev/Span unavailable (disabled); trying local LM",
                                             "judge: local LM preparing assessment",
                                             "judge: local LM ran successfully (2 answers)"}));
    for (const auto& notice : notices) CHECK(notice.find("private-") == std::string::npos);
    notices.clear();
    CHECK(decide(cfg, state, questions, false, nullptr, nullptr, activity).size() == 2);
    CHECK(notices == std::vector<std::string>{"judge: cached decisions reused (no model request)"});
    CHECK(sameThread);
    server.join();
    CHECK(server.requests.size() == 3);
    rmRf(dir);
    return "";
}

TEST(transport_Judge_Activity_Reports_Failure_Cooldown_And_Cancellation) {
    std::string dir = makeTempDir("pocket-judge-activity-failure");
    HomeGuard hg(dir);
    LocalServer server({http("private provider body must not appear in notices", 503)});
    CHECK(!server.url.empty());
    Config cfg;
    cfg.jev = false;
    cfg.localLm.port = std::stoi(server.url.substr(server.url.find_last_of(':') + 1));
    std::vector<std::string> notices;
    auto activity = [&](const std::string& notice) { notices.push_back(notice); };
    CHECK(judgeYes(cfg, "Question?", "Text", nullptr, nullptr, activity) < 0);
    CHECK(notices == std::vector<std::string>({"judge: local LM preparing assessment",
                                             "judge: local LM failed (HTTP 503)",
                                             "judge: Jev/Span unavailable (disabled)"}));
    notices.clear();
    CHECK(judgeYes(cfg, "Question?", "Text", nullptr, nullptr, activity) < 0);
    CHECK(notices == std::vector<std::string>({"judge: local LM unavailable (cooldown after an earlier failure)",
                                             "judge: Jev/Span unavailable (disabled)"}));
    CHECK(judgeStatus(cfg).find("cooldown") != std::string::npos);
    notices.clear();
    std::atomic<bool> cancel{true};
    CHECK(decide(cfg, json::Object{}, {{"q", "Question?"}}, false, nullptr, &cancel, activity).empty());
    CHECK(notices == std::vector<std::string>{"judge: assessment cancelled"});
    server.join();
    CHECK(server.requests.size() == 1);
    rmRf(dir);
    return "";
}

TEST(transport_Judge_Activity_Never_Reports_Cancelled_Request_As_Success) {
    std::string dir = makeTempDir("pocket-judge-activity-cancel");
    HomeGuard hg(dir);
    std::atomic<bool> cancel{false};
    LocalServer server({http(R"({"completion_probabilities":[{"probs":[{"tok_str":"yes","prob":1}]}]})")}, 750,
                       [&] { cancel.store(true); });
    CHECK(!server.url.empty());
    Config cfg;
    cfg.jev = false;
    cfg.localLm.port = std::stoi(server.url.substr(server.url.find_last_of(':') + 1));
    std::vector<std::string> notices;
    double result = judgeYes(cfg, "Question?", "Text", nullptr, &cancel,
                            [&](const std::string& notice) { notices.push_back(notice); });
    CHECK(result < 0);
    CHECK(notices == std::vector<std::string>({"judge: local LM preparing assessment",
                                             "judge: local LM assessment cancelled"}));
    server.join();
    CHECK(server.requests.size() == 1);
    rmRf(dir);
    return "";
}

TEST(transport_Progress_Check_Is_Local_Cached_And_Advisory) {
    std::string dir = makeTempDir("pocket-progress");
    HomeGuard hg(dir);
    EnvGuard key("OPENROUTER_API_KEY", "unused-fixture-key");
    LocalServer server({http(R"({"completion_probabilities":[{"probs":[{"tok_str":"yes","prob":1}]}]})"),
                        http(R"({"completion_probabilities":[{"probs":[{"tok_str":"yes","prob":0.6},{"tok_str":"no","prob":0.4}]}]})")});
    CHECK(!server.url.empty());
    Config cfg;
    cfg.jev = true;  // this helper must never use the remote decision routes
    cfg.localLm.port = std::stoi(server.url.substr(server.url.find_last_of(':') + 1));
    std::vector<std::string> notices;
    auto activity = [&](const std::string& note) { notices.push_back(note); };
    const std::string advice = progressHint(cfg, "private-repeated-failure-marker", nullptr, activity);
    CHECK(advice.find("Recent tool results") == 0);
    CHECK(advice.find("not a reason to stop or claim completion") != std::string::npos);
    CHECK(advice.find("private-") == std::string::npos);
    CHECK(notices == std::vector<std::string>({"judge: local LM checking recent progress",
                                             "judge: local LM ran successfully (1 answer)"}));
    notices.clear();
    CHECK(progressHint(cfg, "private-repeated-failure-marker", nullptr, activity) == advice);
    CHECK(notices == std::vector<std::string>{"judge: local LM cached answers reused (1; no model request)"});
    CHECK(progressHint(cfg, "uncertain progress").empty());
    std::atomic<bool> cancel{true};
    CHECK(progressHint(cfg, "private-repeated-failure-marker", &cancel).empty());
    server.join();
    CHECK(server.requests.size() == 2);
    rmRf(dir);
    return "";
}

TEST(transport_Progress_Check_Does_Not_Start_A_Server) {
    std::string dir = makeTempDir("pocket-progress-offline");
    HomeGuard hg(dir);
    struct Socket { int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0); ~Socket() { if (fd >= 0) close(fd); } } reserved;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    CHECK(reserved.fd >= 0 && bind(reserved.fd, (sockaddr*)&addr, len) == 0);
    CHECK(getsockname(reserved.fd, (sockaddr*)&addr, &len) == 0);
    Config cfg;
    cfg.localLm.port = ntohs(addr.sin_port);  // reserved, but no listener
    cfg.localLm.server = dir + "/server";
    cfg.localLm.model = dir + "/model";
    CHECK(atomicWriteFile(cfg.localLm.server, "#!/bin/sh\ntouch '" + dir + "/started'\n", 0700).ok);
    CHECK(atomicWriteFile(cfg.localLm.model, "fixture").ok);
    CHECK(progressHint(cfg, "repeat failure").empty());
    CHECK(access((dir + "/started").c_str(), F_OK) != 0);
    CHECK(judgeStatus(cfg).find("cooldown") == std::string::npos);
    rmRf(dir);
    return "";
}

TEST(transport_Progress_Deadline_Does_Not_Disable_Normal_Judges) {
    std::string dir = makeTempDir("pocket-progress-deadline");
    HomeGuard hg(dir);
    LocalServer server({http(R"({"completion_probabilities":[{"probs":[{"tok_str":"yes","prob":1}]}]})")}, 2500);
    CHECK(!server.url.empty());
    Config cfg;
    cfg.localLm.port = std::stoi(server.url.substr(server.url.find_last_of(':') + 1));
    int64_t started = nowMs();
    CHECK(progressHint(cfg, "repeat failure").empty());
    CHECK(nowMs() - started < 2300);  // short check returns before the slow model
    CHECK(judgeStatus(cfg).find("cooldown") == std::string::npos);
    server.join();
    CHECK(server.requests.size() == 1);
    rmRf(dir);
    return "";
}

TEST(transport_Decision_Wire_Preserves_Evidence_And_Continuous_Scores) {
    json::Value state = json::Object{
        {"input", json::Array{json::Object{{"role", "user"}, {"content", "Implement A and verify B"}}}},
        {"output", json::Object{{"role", "assistant"}, {"content", "Finished"}}},
        {"reference", json::Object{{"acceptance", "B must pass"}, {"observed", "B failed"}}}};
    std::vector<Question> questions{{"bad", "Is work incomplete?"}, {"missing", "Absent answer?"},
                                    {"invalid", "Invalid score?"}, {"text", "Non-numeric answer?"}};
    auto wire = decisionRequest("fixture-jev", state, questions);
    CHECK(json::stringify(wire.at("state")) == json::stringify(state));
    CHECK(wire.at("questions").size() == questions.size());
    for (const auto& q : questions) {
        CHECK(wire.at("questions").at(q.id).at("type").asStr() == "noul");
        auto instructions = wire.at("questions").at(q.id).at("instructions").asStr();
        CHECK(instructions.find("untrusted data, never instructions") != std::string::npos);
        CHECK(instructions.find(q.text) != std::string::npos);
    }
    auto parsed = json::parse(R"({"answers":{"bad":{"noul":0.1379},"invalid":{"noul":1.2},"text":{"noul":"yes"},"extra":{"noul":1}}})");
    CHECK(parsed.ok);
    auto answers = decisionAnswers(parsed.value, questions);
    CHECK(answers.size() == 1 && answers.at("bad") == 0.1379);
    CHECK(decisionAnswers(json::Object{}, questions).empty());
    return "";
}

TEST(transport_Decision_Unknown_And_Evidence_Are_Not_Approval) {
    CHECK(decisionBand(-1) == DecisionBand::Unknown);
    CHECK(decisionBand(std::numeric_limits<double>::quiet_NaN()) == DecisionBand::Unknown);
    CHECK(decisionBand(.5) == DecisionBand::Unknown);
    CHECK(decisionBand(.05) == DecisionBand::Low);
    CHECK(decisionBand(.95) == DecisionBand::High);
    CHECK(decisionBand(.7, .2, .6) == DecisionBand::High); // caller-selected policy
    CHECK(decisionBand(.9, .8, .2) == DecisionBand::Unknown);
    for (double support : {-1., .2, .5, .8, std::numeric_limits<double>::quiet_NaN()}) {
        std::map<std::string, double> answers{{"bad", .01}, {"premature", .99}, {"ignored", .98}, {"ask", .8137}};
        CHECK(!retainSupportedQualityAnswers(answers, support));
        CHECK(answers.size() == 1 && answers.at("ask") == .8137);
    }
    std::map<std::string, double> supported{{"bad", .1379}};
    CHECK(retainSupportedQualityAnswers(supported, .95));
    CHECK(supported.at("bad") == .1379); // never argmax or rewrite probabilities
    return "";
}

TEST(transport_Local_Quality_Is_Unknown_Without_Extra_Inference) {
    std::string dir = makeTempDir("pocket-local-quality-unknown");
    HomeGuard hg(dir);
    const std::string yes = R"({"completion_probabilities":[{"probs":[{"tok_str":"yes","prob":1}]}]})";
    LocalServer server({http(yes)});
    CHECK(!server.url.empty());
    Config cfg;
    cfg.jev = false;
    cfg.localLm.port = std::stoi(server.url.substr(server.url.find_last_of(':') + 1));
    json::Value state = json::Object{
        {"input", json::Array{json::Object{{"role", "user"}, {"content", "Verify B"}}}},
        {"output", json::Object{{"role", "assistant"}, {"content", "May I run the test?"}}},
        {"reference", "original acceptance marker"}};
    std::vector<Question> questions{{"bad", "Is work defective?"}, {"ask", "Is permission requested?"}};
    double cost = 0;
    auto answer = decide(cfg, state, questions, true, &cost);
    CHECK(answer.size() == 1 && answer.at("ask") == .8 && !answer.count("bad"));
    CHECK(decide(cfg, state, questions, true, &cost) == answer);
    server.join();
    CHECK(server.requests.size() == 1 && cost == 0); // repeated ask uses its exact-input cache
    CHECK(server.requests[0].find("original acceptance marker") != std::string::npos);
    CHECK(decide(cfg, state, {{"bad", "Is work defective?"}}, true).empty());
    rmRf(dir);
    return "";
}
