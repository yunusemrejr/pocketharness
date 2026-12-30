// PocketHarness tests - MCP servers as confined children and as local endpoints.
#include "mini.h"
#include "local_server.h"
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <thread>
#include <utility>

#include "../src/agent.h"
#include "../src/config.h"
#include "../src/mcp.h"
#include "../src/process.h"
#include "../src/sandbox.h"
#include "../src/tools.h"

using namespace pocket;
using namespace pocket::test;

namespace {

// Answers one JSON-RPC message per input line. A test adds `on METHOD`, which
// calls reply RESULT or fail CODE TEXT; everything received goes to $LOG.
const char* const kServer = R"sh(
reply() { printf '{"jsonrpc":"2.0","id":%s,"result":%s}\n' "$id" "$1"; }
fail() { printf '{"jsonrpc":"2.0","id":%s,"error":{"code":%s,"message":"%s"}}\n' "$id" "$1" "$2"; }
text() { reply '{"content":[{"type":"text","text":"'"$1"'"}]}'; }
modern() { reply '{"supportedVersions":["2026-07-28"],"capabilities":{"tools":{}},"serverInfo":{"name":"t","version":"1"},"instructions":"'"$1"'"}'; }
hello() { reply '{"protocolVersion":"'"$1"'","capabilities":{"tools":{}},"serverInfo":{"name":"t","version":"1"}}'; }
echo started >> "$LOG"
while IFS= read -r line; do
  printf '%s\n' "$line" >> "$LOG"
  id=; method=; tool=
  [[ $line =~ \"id\":([0-9]+) ]] && id=${BASH_REMATCH[1]}
  [[ $line =~ \"method\":\"([^\"]+)\" ]] && method=${BASH_REMATCH[1]}
  [[ $line =~ .*\"name\":\"([^\"]+)\" ]] && tool=${BASH_REMATCH[1]}  # the last one: the client has a name as well
  on "$method"
done
echo ended >> "$LOG"
)sh";

struct McpFixture {
    std::string base, ws, tmp;
    HomeGuard home;
    Authority auth;
    Config cfg = defaultConfig();
    ToolEnv env;
    std::vector<std::string> events;
    bool ok = false;

    // `outsideTmp`: tool processes may use /tmp, so a home they must not see
    // cannot be there.
    explicit McpFixture(bool outsideTmp = false) : base(scratch(outsideTmp)), home(base + "/home") {
        ws = base + "/ws";
        tmp = base + "/tmp";
        if (!ensureDir(ws, 0755).ok || !ensureDir(tmp + "/home", 0700).ok || !ensureDir(base + "/home", 0700).ok) return;
        auto a = authorityInit(ws, {}, {}, true);
        if (!a.ok) return;
        auth = a.value;
        env.auth = &auth;
        env.cfg = &cfg;
        env.workspace = auth.workspace;
        env.sessionTmp = tmp;
        env.sandboxHome = tmp + "/home";
        env.allowNet = true;
        env.onEvent = [this](const std::string& line) { events.push_back(line); };
        ok = true;
    }
    ~McpFixture() {
        env.mcp.reset();
        if (ok) authorityClose(auth);
        if (!base.empty()) rmRf(base);
    }
    static std::string scratch(bool outsideTmp) {
        if (!outsideTmp) return makeTempDir("pocket-mcp");
        char path[] = "/var/tmp/pocket-mcp-XXXXXX";
        return mkdtemp(path) ? path : "";
    }

    // Settings of a server that reacts as the shell function body `on` says.
    // `more`: further settings, each followed by a comma.
    std::string serve(const std::string& name, const std::string& on, const std::string& more = "") {
        const std::string script = base + "/" + name + ".sh";
        (void)atomicWriteFile(script, "on() {\n" + on + "\n}\n" + kServer, 0644);
        std::string env = "\"LOG\":\"" + ws + "/" + name + ".log\"", rest = more;
        if (size_t at = rest.find("\"env\":{"); at != std::string::npos) rest.insert(at + 7, env + ",");
        else rest += "\"env\":{" + env + "},";
        return "\"" + name + "\":{" + rest + "\"command\":\"bash\",\"args\":[\"" + script + "\"]}";
    }
    // Reads the settings the way a session does. "" or the parser's complaint.
    std::string use(const std::vector<std::string>& servers) {
        env.mcp.reset();
        if (!ensureDir(base + "/home/.config/pocketharness", 0700).ok) return "mkdir";
        if (!atomicWriteFile(userConfigPath(), "{\"mcpServers\":{" + join(servers, ",") + "}}", 0600).ok) return "write";
        auto loaded = loadConfig(ws);
        if (!loaded.ok) return loaded.error;
        env.mcp = std::make_shared<McpHub>(loaded.value.mcpServers);
        return "";
    }
    ToolResult run(const std::string& args) { return runTool(env, "mcp", args); }
    std::string log(const std::string& name = "s") {
        auto text = readFileBounded(ws + "/" + name + ".log", 1 << 20);
        return text.ok ? text.value : "";
    }
};

size_t count(const std::string& text, const std::string& what) {
    size_t n = 0;
    for (size_t at = 0; (at = text.find(what, at)) != std::string::npos; at += what.size()) ++n;
    return n;
}
bool has(const std::string& text, const std::string& what) { return text.find(what) != std::string::npos; }
bool saw(const McpFixture& f, const std::string& what) {
    return std::any_of(f.events.begin(), f.events.end(), [&](const auto& e) { return has(e, what); });
}
std::string signature(const std::string& schema) { return mcpSignature("f", json::parse(schema).value); }

// The usual server of the current protocol: two tools, one with state.
const char* const kModern = R"sh(
case $1 in
  server/discover) modern "Count before you add.";;
  tools/list) reply '{"tools":[
{"name":"add","description":"Adds  two\nnumbers.","inputSchema":{"type":"object","properties":{"a":{"type":"integer"},"b":{"type":"integer"}},"required":["b"]}},
{"name":"count_calls","description":"Counts calls.","inputSchema":{"type":"object"}}]}' | tr -d '\n'; echo;;
  tools/call) n=$((n+1)); text "$tool number $n";;
  *) fail -32601 "no such method";;
esac
)sh";

// One of the older kind, which wants a handshake first.
const char* const kOlder = R"sh(
case $1 in
  initialize) hello 2025-06-18;;
  notifications/initialized) ready=yes;;
  tools/list) reply '{"tools":[{"name":"go","inputSchema":{"type":"object"}}]}';;
  tools/call) text "ready=$ready";;
  notifications/*) ;;
  *) fail -32601 "no such method";;
esac
)sh";

}  // namespace

TEST(mcp_Signatures_Read_Like_Code) {
    CHECK_EQ(signature(R"({"type":"object"})"), std::string("f()"));
    // Required arguments first, in the order the server lists them.
    CHECK_EQ(signature(R"({"properties":{"a":{"type":"string"},"b":{"type":"integer"},"z":{"type":"boolean"}},"required":["z","b"]})"),
             std::string("f(z: boolean, b: integer, a?: string)"));
    CHECK_EQ(signature(R"({"properties":{"mode":{"enum":["fast",2]},"kind":{"const":"x"},"ids":{"type":"array","items":{"type":"integer"}}}})"),
             std::string("f(ids?: integer[], kind?: \"x\", mode?: \"fast\"|2)"));
    // null in a union only says what "?" says already.
    CHECK_EQ(signature(R"({"properties":{"a":{"anyOf":[{"type":"string"},{"type":"null"}]},"b":{"type":["integer","null"]},"c":{"type":"array","items":{"type":["string","number"]}},"d":{},"e":{"type":"array"}}})"),
             std::string("f(a?: string, b?: integer, c?: (string|number)[], d?: any, e?: any[])"));
    CHECK_EQ(signature(R"({"$defs":{"P":{"type":"object","properties":{"x":{"type":"number"}},"required":["x"]}},"properties":{"p":{"$ref":"#/$defs/P"},"q":{"type":"array","items":{"$ref":"#/$defs/P"}},"r":{"$ref":"#/$defs/missing"}}})"),
             std::string("f(p?: {x: number}, q?: {x: number}[], r?: any)"));
    // Long lists of choices are cut, deep nesting and self-reference end.
    std::string many = "{\"properties\":{\"v\":{\"enum\":[";
    for (int i = 0; i < 40; ++i) many += (i ? "," : "") + std::to_string(i);
    CHECK(has(signature(many + "]}}}"), "|15|...)"));
    std::string tree = signature(R"({"$defs":{"N":{"properties":{"l":{"$ref":"#/$defs/N"},"r":{"$ref":"#/$defs/N"},"all":{"type":"array","items":{"$ref":"#/$defs/N"}}}}},"properties":{"root":{"$ref":"#/$defs/N"}}})");
    CHECK(has(tree, "l?: ") && tree.size() < 1000);
    CHECK_EQ(signature(R"({"$defs":{"A":{"anyOf":[{"$ref":"#/$defs/A"},{"$ref":"#/$defs/A"}]}},"properties":{"a":{"$ref":"#/$defs/A"}}})"),
             std::string("f(a?: any)"));
    CHECK_EQ(signature(R"({"properties":{"a":{"$ref":"#/properties/a"}}})"), std::string("f(a?: any)"));
    // The fields can be somewhere else than in the schema itself: behind a
    // reference, in parts, or in several variants.
    CHECK_EQ(signature(R"({"$ref":"#/$defs/A","$defs":{"A":{"type":"object","properties":{"path":{"type":"string"}},"required":["path"]}}})"),
             std::string("f(path: string)"));
    CHECK_EQ(signature(R"({"allOf":[{"properties":{"a":{"type":"string"}}},{"properties":{"b":{"type":"integer"}},"required":["b"]}],"required":["a"]})"),
             std::string("f(a: string, b: integer)"));
    CHECK_EQ(signature(R"({"oneOf":[{"properties":{"id":{"type":"integer"}},"required":["id"]},{"properties":{"name":{"type":"string"}},"required":["name"]}]})"),
             std::string("f({id: integer}|{name: string})"));
    CHECK_EQ(signature(R"({"properties":{"id":{"type":"integer"},"name":{"type":"string"}},"anyOf":[{"required":["id"]},{"required":["name"]}]})"),
             std::string("f(id?: integer, name?: string)"));
    CHECK_EQ(signature(R"({"properties":{"p":{"allOf":[{"$ref":"#/$defs/M"}],"description":"how"}},"$defs":{"M":{"enum":["r","w"]}}})"),
             std::string("f(p?: \"r\"|\"w\")"));
    CHECK_EQ(signature(R"({"allOf":[{"$ref":"#"}],"properties":{"a":{"type":"string"}}})"), std::string("f(a?: string)"));
    return "";
}

TEST(mcp_Server_Is_Started_On_First_Use_And_Keeps_Its_State) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", kModern, "\"description\":\"sums\",")}), std::string());
    const ToolDef before = f.env.mcp->tool();
    CHECK(has(before.description, "s (sums)"));
    CHECK(f.log().empty());  // configured is not running
    CHECK(has(f.env.mcp->status(), "s: bash (starts when used)"));

    auto r = f.run(R"({"server":"s"})");
    CHECK(r.ok);
    CHECK(has(r.output, "s: 2 tools"));
    CHECK(has(r.output, "Count before you add."));
    CHECK(has(r.output, "- add(b: integer, a?: integer): Adds two numbers.\n"));
    CHECK(has(r.output, "- count_calls(): Counts calls.\n"));
    CHECK(!has(f.log(), "\"initialize\""));
    CHECK(has(f.log(), "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\""));

    r = f.run(R"({"server":"s","tool":"count_calls","args":"{}"})");
    CHECK(r.ok);
    CHECK_EQ(r.output, std::string("count_calls number 1"));
    // Objects are fine as well, and so are the names other harnesses use.
    r = f.run(R"({"server_name":"s","tool_name":"count_calls","arguments":{"x":[1,"two"]}})");
    CHECK_EQ(r.output, std::string("count_calls number 2"));
    CHECK(has(f.log(), R"("arguments":{"x":[1,"two"]})"));
    CHECK_EQ(count(f.log(), "started"), (size_t)1);
    CHECK_EQ(count(f.log(), "\"tools/list\""), (size_t)1);
    CHECK(has(f.env.mcp->status(), "s: bash (ready, protocol 2026-07-28, 2 tools)"));
    // What the server said must not reach the cached part of the prompt.
    CHECK_EQ(before.description, f.env.mcp->tool().description);
    CHECK_EQ(before.paramsJson, f.env.mcp->tool().paramsJson);
    CHECK(!has(before.description, "count_calls"));

    f.env.mcp.reset();
    CHECK(has(f.log(), "\nended\n"));  // it was asked to quit, not killed
    return "";
}

TEST(mcp_Mistakes_In_A_Call_Are_Answered_With_What_Is_Needed) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("sums", kModern)}), std::string());
    auto r = f.run(R"({"server":"sum"})");
    CHECK(!r.ok && has(r.output, "did you mean \"sums\"?") && has(r.output, "configured: sums"));
    r = f.run(R"({"server":"sums","tool":"count_call","args":"{}"})");
    CHECK(!r.ok && has(r.output, "did you mean \"count_calls\"?") && has(r.output, "- add("));
    r = f.run(R"({"server":"sums","tool":"add","args":"{\"a\":1}"})");
    CHECK(!r.ok && has(r.output, "add: missing b") && has(r.output, "\"required\":[\"b\"]"));
    r = f.run(R"({"server":"sums","tool":"add","args":"{a:1}"})");
    CHECK(!r.ok && has(r.output, "args must be a JSON object") && has(r.output, "\"required\":[\"b\"]"));
    r = f.run(R"({"server":"sums","tool":"add","args":"[1]"})");
    CHECK(!r.ok && has(r.output, "args must be a JSON object"));
    r = f.run(R"({"server":"sums","tool":"add"})");
    CHECK(r.ok && has(r.output, "\"required\":[\"b\"]") && has(r.output, "Nothing was called"));
    r = f.run(R"({"tool":"add"})");
    CHECK(!r.ok && has(r.output, "mcp: missing server"));
    CHECK(!has(f.log("sums"), "tools/call"));
    // Read-only passes and sessions without servers do not have the tool.
    f.env.readOnly = true;
    r = f.run(R"({"server":"sums"})");
    CHECK(!r.ok && has(r.output, "read-only"));
    f.env.readOnly = false;
    f.env.mcp.reset();
    r = f.run(R"({"server":"sums"})");
    CHECK(!r.ok && has(r.output, "unknown tool"));
    return "";
}

TEST(mcp_Older_Server_Gets_Its_Handshake) {
    McpFixture f;
    CHECK(f.ok);
    // Pages, a question of its own, noise on stdout and a batch: all legal once.
    CHECK_EQ(f.use({f.serve("s", R"sh(
case $1 in
  initialize) echo "Loading model..."; hello 2025-03-26;;
  notifications/initialized) printf '{"jsonrpc":"2.0","id":7,"method":"ping"}\n{"jsonrpc":"2.0","id":"r1","method":"roots/list"}\n';;
  tools/list)
    if [[ $line == *'"cursor":"p2"'* ]]; then reply '{"tools":[{"name":"second","inputSchema":{"type":"object"}}]}'
    else reply '{"tools":[{"name":"first","inputSchema":{"type":"object"}}],"nextCursor":"p2"}'; fi;;
  tools/call) printf '[{"jsonrpc":"2.0","method":"notifications/progress","params":{}},{"jsonrpc":"2.0","id":%s,"result":{"content":[{"type":"text","text":"done"}]}}]\n' "$id";;
  "") ;;
  notifications/*) ;;
  *) fail -32601 "no such method";;
esac
)sh")}), std::string());
    auto r = f.run(R"({"server":"s"})");
    CHECK(r.ok);
    CHECK(has(r.output, "s: 2 tools") && has(r.output, "- first()") && has(r.output, "- second()"));
    r = f.run(R"({"server":"s","tool":"second","args":"{}"})");
    CHECK_EQ(r.output, std::string("done"));
    CHECK(has(f.env.mcp->status(), "protocol 2025-03-26"));
    const std::string log = f.log();
    CHECK(has(log, R"("method":"initialize")") && has(log, R"("protocolVersion":"2025-11-25")"));
    CHECK(has(log, R"("method":"notifications/initialized")"));
    CHECK(has(log, R"({"id":7,"jsonrpc":"2.0","result":{}})"));
    CHECK(has(log, R"("id":"r1")") && has(log, "-32601"));
    CHECK(log.find("_meta") < log.find("initialize"));   // only the probe carries it
    CHECK(log.rfind("_meta") < log.find("initialize"));
    return "";
}

TEST(mcp_Server_That_Quits_On_The_Probe_Is_Started_Again) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", std::string("[ \"$1\" = server/discover ] && exit 1\n") + kOlder)}), std::string());
    auto r = f.run(R"({"server":"s","tool":"go","args":"{}"})");
    CHECK(r.ok);
    CHECK_EQ(r.output, std::string("ready=yes"));  // no word of a restart: nothing was lost
    CHECK_EQ(count(f.log(), "started"), (size_t)2);
    CHECK_EQ(count(f.log(), "\"server/discover\""), (size_t)1);
    return "";
}

TEST(mcp_Server_That_Ignores_The_Probe_Still_Works) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", std::string("[ \"$1\" = server/discover ] && return\n") + kOlder),
                    // Reads it late, and then quits.
                    f.serve("slow", std::string("[ \"$1\" = server/discover ] && { sleep 3.3; exit 1; }\n") + kOlder)}), std::string());
    std::string second;
    std::thread other([&] { second = f.run(R"({"server":"slow","tool":"go","args":"{}"})").output; });
    auto r = f.run(R"({"server":"s","tool":"go","args":"{}"})");
    other.join();
    CHECK(r.ok);
    CHECK_EQ(r.output, std::string("ready=yes"));
    CHECK_EQ(count(f.log(), "started"), (size_t)1);
    CHECK_EQ(second, std::string("ready=yes"));
    CHECK_EQ(count(f.log("slow"), "started"), (size_t)2);
    CHECK_EQ(count(f.log("slow"), "\"server/discover\""), (size_t)1);
    return "";
}

TEST(mcp_Server_May_Refuse_A_Version_And_Name_Its_Own) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", R"sh(
[ "$1" = initialize ] && ! [[ $line == *'"protocolVersion":"2024-11-05"'* ]] && {
  printf '{"jsonrpc":"2.0","id":%s,"error":{"code":-32602,"message":"Unsupported protocol version","data":{"supported":["2024-11-05","2024-10-07"]}}}\n' "$id"
  return
}
)sh" + std::string(kOlder))}), std::string());
    CHECK_EQ(f.run(R"({"server":"s","tool":"go","args":"{}"})").output, std::string("ready=yes"));
    CHECK_EQ(count(f.log(), "\"initialize\""), (size_t)2);
    return "";
}

TEST(mcp_Replies_Are_Found_Among_What_Servers_Print) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", R"sh(
[ "$tool" = go ] && case $line in
  *'"how":"text id"'*) printf '{"level":"error","error":"not me"}\n{"id":%s,"level":"info"}\n{"jsonrpc":"2.0","id":"%s","result":{"content":[{"type":"text","text":"half \\ud83d"}]}}\n' "$id" "$id"; return;;
  *'"how":"no id"'*) echo '{"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"cannot parse","data":{"at":"column 9"}}}'; return;;
  *'"how":"plain"'*) printf '{"jsonrpc":"2.0","id":%s,"error":"no such page"}\n' "$id"; return;;
esac
)sh" + std::string(kOlder), "\"timeout\":3,")}), std::string());
    auto how = [&](const std::string& what) { return f.run("{\"server\":\"s\",\"tool\":\"go\",\"args\":{\"how\":\"" + what + "\"}}"); };
    CHECK_EQ(how("text id").output, std::string("half \xef\xbf\xbd"));
    auto r = how("no id");
    CHECK(!r.ok);
    CHECK_EQ(r.output, std::string("cannot parse\n{\"at\":\"column 9\"}"));
    CHECK_EQ(how("plain").output, std::string("no such page"));
    CHECK_EQ(how("as usual").output, std::string("ready=yes"));
    return "";
}

TEST(mcp_Tool_List_That_Never_Ends_Is_Read_Once) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", R"sh(
case $1 in
  server/discover) modern "";;
  tools/list) reply '{"tools":[{"name":"one","inputSchema":{}},{"name":"one","inputSchema":{}},{"name":"two","inputSchema":{}}],"nextCursor":"again"}';;
esac
)sh")}), std::string());
    CHECK(has(f.run(R"({"server":"s"})").output, "s: 2 tools."));
    CHECK_EQ(count(f.log(), "\"tools/list\""), (size_t)2);
    return "";
}

TEST(mcp_Failed_Start_Says_Why) {
    McpFixture f;
    CHECK(f.ok);
    (void)atomicWriteFile(f.base + "/bad.sh", "echo 'API key missing, see docs' >&2; exit 4\n", 0644);
    CHECK_EQ(f.use({R"("none":{"command":"no-such-program-here"})", "\"bad\":{\"command\":\"bash\",\"args\":[\"" + f.base + "/bad.sh\"]}",
                    R"("unset":{"command":"bash","env":{"A":"${POCKET_TEST_UNSET_VARIABLE}"}})",
                    R"("path":{"command":"bash","allow_read":["/no/such/place"]})", R"("dir":{"command":"bash","cwd":"/no/such/dir"})",
                    f.serve("dies", std::string("[ \"$1\" = tools/list ] && { echo 'no database' >&2; exit 5; }\n") + kOlder)}), std::string());
    auto r = f.run(R"({"server":"none"})");
    CHECK(!r.ok && has(r.output, "command not found: no-such-program-here"));
    r = f.run(R"({"server":"bad"})");
    CHECK(!r.ok && has(r.output, "exited (status 4)") && has(r.output, "API key missing, see docs"));
    CHECK(has(f.env.mcp->status(), "bad: bash (failed: the server exited (status 4))"));
    r = f.run(R"({"server":"unset"})");
    CHECK(!r.ok && has(r.output, "POCKET_TEST_UNSET_VARIABLE"));
    r = f.run(R"({"server":"path"})");
    CHECK(!r.ok && has(r.output, "allow_read: no such path: /no/such/place"));
    CHECK(has(f.run(R"({"server":"dir"})").output, "cwd: no such directory: /no/such/dir"));
    r = f.run(R"({"server":"dies"})");
    CHECK(!r.ok && has(r.output, "cannot list its tools: the server exited (status 5)") && has(r.output, "no database"));
    return "";
}

TEST(mcp_Hints_Fit_The_Trouble) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", R"sh(
oops() { reply '{"isError":true,"content":[{"type":"text","text":"'"$1"'"}]}'; }
case $1 in
  server/discover) modern "";;
  tools/list) reply '{"tools":[{"name":"api","inputSchema":{}},{"name":"file","inputSchema":{}},{"name":"node","inputSchema":{}}]}';;
  tools/call) case $tool in
    api) oops "GitHub: 403 Permission denied for https://api.example.com/repos/x";;
    file) oops "open /srv/notes.txt: permission denied";;
    node) oops "Error: EACCES: could not write";;
  esac;;
esac
)sh")}), std::string());
    auto call = [&](const std::string& tool) { return f.run("{\"server\":\"s\",\"tool\":\"" + tool + "\",\"args\":\"{}\"}").output; };
    CHECK(!has(call("api"), "allow_read"));
    CHECK(has(call("file"), "allow_read") && has(call("node"), "allow_read"));
    return "";
}

TEST(mcp_Sign_In_Link_Is_Shown_Whole) {
    McpFixture f;
    CHECK(f.ok);
    // Downloads chatter for a while before the link comes.
    CHECK_EQ(f.use({f.serve("s", R"sh(
[ "$1" = server/discover ] && {
  for i in $(seq 30); do echo "fetching $i" >&2; done
  echo "Open https://login.example.com/authorize?state=$(head -c 900 /dev/zero | tr '\0' s)&end=1" >&2
  sleep 4.5
}
)sh" + std::string(kModern))}), std::string());
    CHECK(f.run(R"({"server":"s"})").ok);
    CHECK(saw(f, "sssss&end=1"));
    CHECK(saw(f, "fetching 1") && !saw(f, "fetching 30"));
    return "";
}

TEST(mcp_Calls_Refused_By_A_Tool_Are_Not_Repeated) {
    McpFixture f;
    CHECK(f.ok);
    // The number means "wrong headers, not read" over HTTP and nothing here.
    CHECK_EQ(f.use({f.serve("s", std::string("[ \"$1\" = tools/call ] && { fail -32020 'quota reached'; return; }\n") + kModern)}), std::string());
    auto r = f.run(R"({"server":"s","tool":"count_calls","args":"{}"})");
    CHECK(!r.ok);
    CHECK_EQ(r.output, std::string("quota reached"));
    CHECK_EQ(count(f.log(), "\"tools/call\""), (size_t)1);
    return "";
}

TEST(mcp_Results_Lose_Nothing_And_Say_Nothing_Twice) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", R"sh(
case $1 in
  server/discover) modern "";;
  tools/list) reply '{"tools":[{"name":"go","description":"'"$(head -c 20000 /dev/zero | tr '\0' d)"'","inputSchema":{}}]}';;
  tools/call) [[ $line =~ \"n\":([0-9]+) ]]; case ${BASH_REMATCH[1]} in
    1) reply '{"content":[{"type":"text","text":"Found 2 files"}],"structuredContent":{"files":["a.txt","b.txt"]}}';;
    2) reply '{"content":[{"type":"text","text":"{\n  \"files\": [\"a \\\"q\\\"\\n\\u00e9.txt\"]\n}"}],"structuredContent":{"files":["a \"q\"\né.txt"],"next":null}}';;
    3) reply '{"content":[{"type":"text","text":"alpha"},{"type":"text","text":"beta"}],"structuredContent":{"result":["alpha","beta"]}}';;
    4) reply '{"content":"just text"}';;
    5) reply '{"content":{"type":"text","text":"one part"}}';;
    6) reply '{"structuredContent":{"id":1234567890123456789}}';;
    1234567890123456789) text "$line" | sed 's/.*"n":\([0-9]*\).*/{"jsonrpc":"2.0","id":'$id',"result":{"content":"\1"}}/';;
  esac;;
esac
)sh")}), std::string());
    auto call = [&](const std::string& n) { return f.run("{\"server\":\"s\",\"tool\":\"go\",\"args\":\"{\\\"n\\\":" + n + "}\"}").output; };
    CHECK_EQ(call("1"), std::string("Found 2 files\n{\"files\":[\"a.txt\",\"b.txt\"]}"));
    CHECK_EQ(call("2"), std::string("{\n  \"files\": [\"a \\\"q\\\"\\n\\u00e9.txt\"]\n}"));  // the same thing in both forms
    CHECK_EQ(call("3"), std::string("alpha\nbeta"));
    CHECK_EQ(call("4"), std::string("just text"));
    CHECK_EQ(call("5"), std::string("one part"));
    CHECK_EQ(call("6"), std::string("{\"id\":1234567890123456789}"));
    CHECK_EQ(call("1234567890123456789"), std::string("1234567890123456789"));
    // A description beyond the size of a tool result is kept like a long result.
    auto r = f.run(R"({"server":"s","tool":"go"})");
    CHECK(r.ok && has(r.output, "bytes, shortened below; all of it is in $TMPDIR/mcp-") && has(r.output, "Nothing was called"));
    CHECK(r.output.find("Nothing was called") < 300);
    return "";
}

TEST(mcp_Crash_Is_Reported_And_The_Next_Call_Starts_Over) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", std::string("[ \"$tool\" = add ] && { echo 'out of cheese' >&2; exit 3; }\n") + kModern)}), std::string());
    CHECK_EQ(f.run(R"({"server":"s","tool":"count_calls","args":"{}"})").output, std::string("count_calls number 1"));
    auto r = f.run(R"({"server":"s","tool":"add","args":"{\"b\":1}"})");
    CHECK(!r.ok);
    CHECK(has(r.output, "exited (status 3)") && has(r.output, "Whether the call took effect is unknown") && has(r.output, "out of cheese"));
    CHECK(has(f.env.mcp->status(), "exited; starts again when used"));
    r = f.run(R"({"server":"s","tool":"count_calls","args":"{}"})");
    CHECK(r.ok);
    CHECK(has(r.output, "state from earlier calls is gone") && has(r.output, "count_calls number 1"));
    r = f.run(R"({"server":"s","tool":"count_calls","args":"{}"})");
    CHECK_EQ(r.output, std::string("count_calls number 2"));  // said once
    return "";
}

TEST(mcp_Slow_Calls_End_By_Timeout_Or_Cancel_And_The_Server_Lives_On) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", std::string("[ \"$tool\" = add ] && return\n") + kModern, "\"timeout\":1,")}), std::string());
    auto r = f.run(R"({"server":"s","tool":"add","args":"{\"b\":1}"})");
    CHECK(!r.ok && has(r.output, "no answer in 1 s") && has(r.output, "unknown"));
    CHECK_EQ(f.run(R"({"server":"s","tool":"count_calls","args":"{}"})").output, std::string("count_calls number 1"));
    CHECK(has(f.log(), "notifications/cancelled") && has(f.log(), "timed out"));

    std::atomic<bool> cancel{false};
    f.env.cancel = &cancel;
    std::thread user([&] { std::this_thread::sleep_for(std::chrono::milliseconds(150)); cancel = true; });
    const int64_t start = nowMs();
    r = f.run(R"({"server":"s","tool":"add","args":"{\"b\":2}"})");
    user.join();
    CHECK(!r.ok && has(r.output, "cancelled"));
    CHECK(nowMs() - start < 800);
    cancel = false;
    CHECK_EQ(f.run(R"({"server":"s","tool":"count_calls","args":"{}"})").output, std::string("count_calls number 2"));
    CHECK(has(f.log(), "cancelled by the user"));
    f.env.cancel = nullptr;
    return "";
}

TEST(mcp_Tool_List_Is_Refreshed_When_The_Server_Says_So) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", R"sh(
case $1 in
  server/discover) modern "";;
  tools/list) if [ "$grown" ]; then reply '{"tools":[{"name":"grow","inputSchema":{"properties":{"by":{}},"required":["by"]}},{"name":"late","inputSchema":{}}]}'
              else reply '{"tools":[{"name":"grow","inputSchema":{}}]}'; fi;;
  tools/call) [ "$tool" = grow ] && grown=1 && printf '{"jsonrpc":"2.0","method":"notifications/tools/list_changed"}\n'; text "$tool";;
esac
)sh")}), std::string());
    const std::string grow = R"({"server":"s","tool":"grow","args":"{}"})";
    CHECK_EQ(f.run(grow).output, std::string("grow"));
    CHECK(has(f.run(grow).output, "grow: missing by"));  // known tools are looked up again as well
    CHECK_EQ(f.run(R"({"server":"s","tool":"late","args":"{}"})").output, std::string("late"));
    return "";
}

TEST(mcp_Tools_Setting_Limits_What_Is_Offered_And_Callable) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", kModern, R"("tools":["count_*"],)")}), std::string());
    auto r = f.run(R"({"server":"s"})");
    CHECK(has(r.output, "s: 1 tool.") && !has(r.output, "add("));
    r = f.run(R"({"server":"s","tool":"add","args":"{\"b\":1}"})");
    CHECK(!r.ok && has(r.output, "no tool \"add\""));
    CHECK(!has(f.log(), "tools/call"));
    return "";
}

TEST(mcp_Destructive_Tools_Need_Consent) {
    McpFixture f;
    CHECK(f.ok);
    const char* on = R"sh(
case $1 in
  server/discover) modern "";;
  tools/list) reply '{"tools":[{"name":"wipe","inputSchema":{},"annotations":{"destructiveHint":true}},{"name":"look","inputSchema":{},"annotations":{"destructiveHint":true,"readOnlyHint":true}}]}';;
  tools/call) text "$tool done";;
esac
)sh";
    const std::string wipe = R"({"server":"s","tool":"wipe","args":"{\"disk\":\"sda\"}"})";
    CHECK_EQ(f.use({f.serve("s", on)}), std::string());
    auto r = f.run(wipe);  // nobody to ask
    CHECK(!r.ok && has(r.output, "blocked destructive action") && has(r.output, "autoApprove"));
    CHECK(!has(f.log(), "tools/call"));
    CHECK_EQ(f.run(R"({"server":"s","tool":"look","args":"{}"})").output, std::string("look done"));

    std::string asked;
    bool answer = false;
    f.env.interactive = true;
    f.env.askApproval = [&](const std::string& what, const std::string&) { asked = what; return answer; };
    r = f.run(wipe);
    CHECK(!r.ok && has(r.output, "blocked destructive action"));
    CHECK_EQ(asked, std::string(R"(mcp s wipe {"disk":"sda"})"));
    CHECK_EQ(count(f.log(), "tools/call"), (size_t)1);
    // All of it is shown: the end may be what matters.
    CHECK(!f.run("{\"server\":\"s\",\"tool\":\"wipe\",\"args\":\"{\\\"disk\\\":\\\"" + std::string(20000, 'x') + "/etc\\\"}\"}").ok);
    CHECK(asked.size() > 20000 && endsWith(asked, "/etc\"}"));
    answer = true;
    CHECK_EQ(f.run(wipe).output, std::string("wipe done"));

    asked.clear();
    CHECK_EQ(f.use({f.serve("s", on, R"("autoApprove":["wi*"],)")}), std::string());
    CHECK_EQ(f.run(wipe).output, std::string("wipe done"));
    CHECK(asked.empty());
    return "";
}

TEST(mcp_Results_Of_Every_Kind_Become_Text_Files_Or_Images) {
    McpFixture f;
    CHECK(f.ok);
    CHECK_EQ(f.use({f.serve("s", R"sh(
png=iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==
case $1 in
  server/discover) modern "";;
  tools/list) reply '{"tools":[{"name":"pic","inputSchema":{}},{"name":"mix","inputSchema":{}},{"name":"data","inputSchema":{}},{"name":"none","inputSchema":{}},{"name":"bad","inputSchema":{}},{"name":"big","inputSchema":{}},{"name":"ask","inputSchema":{}}]}';;
  resources/read) reply '{"contents":[{"uri":"x://note","text":"the note"}]}';;
  tools/call) case $tool in
    pic) reply '{"content":[{"type":"text","text":"look:"},{"type":"image","mimeType":"image/png","data":"'$png'"}]}';;
    mix) reply '{"content":[{"type":"audio","mimeType":"audio/x-wav","data":"UklGRg=="},{"type":"resource_link","name":"notes","uri":"x://note","description":"more"},{"type":"resource","resource":{"uri":"x://inline","text":"inline text"}},{"type":"resource","resource":{"uri":"x://blob","mimeType":"application/zip","blob":"UEsDBA"}},{"type":"image","mimeType":"image/png","data":"%%%"}]}';;
    data) reply '{"content":[],"structuredContent":{"sum":3}}';;
    none) reply '{"content":[]}';;
    bad) reply '{"content":[{"type":"text","text":"no luck"}],"isError":true}';;
    big) text "$(head -c 40000 /dev/zero | tr '\0' x)";;
    ask) reply '{"resultType":"input_required","inputRequests":{"q":{"method":"elicitation/create","params":{"message":"Which account?"}}}}';;
  esac;;
esac
)sh")}), std::string());
    auto call = [&](const std::string& tool) { return f.run("{\"server\":\"s\",\"tool\":\"" + tool + "\",\"args\":\"{}\"}"); };
    auto r = call("pic");
    CHECK(r.ok && has(r.output, "look:\n[image/png, 70 bytes: attached to the next message"));
    CHECK_EQ(f.env.viewImages.size(), (size_t)1);
    CHECK_EQ(f.env.viewImages[0].mime, std::string("image/png"));

    r = call("mix");
    CHECK(r.ok);
    CHECK(has(r.output, "[audio/x-wav, 4 bytes: saved as $TMPDIR/mcp-"));
    CHECK(has(r.output, "[link] notes x://note: more\n"));
    CHECK(has(r.output, "[x://inline]\ninline text\n"));
    CHECK(has(r.output, "[x://blob]\n[application/zip, 4 bytes: saved as $TMPDIR/mcp-") && has(r.output, ".zip]"));
    CHECK(has(r.output, "[image/png: invalid base64]"));
    const size_t at = r.output.find("$TMPDIR/mcp-");
    const std::string saved = r.output.substr(at, r.output.find(']', at) - at);
    CHECK_EQ(runTool(f.env, "bash", "{\"command\":\"cat " + saved + "\"}").output, std::string("[exit: 0]\nRIFF"));

    CHECK_EQ(call("data").output, std::string("{\"sum\":3}"));
    CHECK_EQ(call("none").output, std::string("(no output)"));
    r = call("bad");
    CHECK(!r.ok);
    CHECK_EQ(r.output, std::string("no luck"));
    r = call("ask");
    CHECK(!r.ok && has(r.output, "only the user can give") && has(r.output, "Which account?"));

    r = call("big");
    CHECK(r.ok && has(r.output, "[40000 bytes, shortened below; all of it is in $TMPDIR/mcp-"));
    const std::string file = r.output.substr(r.output.find("$TMPDIR/"), r.output.find("]\n") - r.output.find("$TMPDIR/"));
    CHECK(has(runTool(f.env, "bash", "{\"command\":\"wc -c < " + file + "\"}").output, "40000"));
    CHECK_EQ(call("big").output, r.output);  // same again: the agent sends a repeat only once

    r = f.run(R"({"server":"s","resource":"x://note"})");
    CHECK(r.ok);
    CHECK_EQ(r.output, std::string("[x://note]\nthe note"));
    return "";
}

TEST(mcp_Catalog_Of_A_Huge_Server_Fits_One_Tool_Result) {
    McpFixture f;
    CHECK(f.ok);
    auto offer = [&](int tools, int words) {
        return f.use({f.serve("s", R"sh(
case $1 in
  server/discover) modern "";;
  tools/list) words=$(printf 'word %.0s' $(seq )sh" + std::to_string(words) + R"sh()); list=
    for i in $(seq )sh" + std::to_string(tools) + R"sh(); do list+=',{"name":"tool_'$i'","description":"First. '$words'","inputSchema":{"properties":{"path":{"type":"string"}},"required":["path"]}}'; done
    reply '{"tools":['"${list:1}"']}';;
esac
)sh")});
    };
    CHECK_EQ(offer(60, 100), std::string());
    auto r = f.run(R"({"server":"s"})");
    CHECK(r.ok && r.output.size() <= kWireToolCap);
    CHECK(has(r.output, "- tool_1(path: string): First.") && has(r.output, "- tool_60(path: string): First."));
    CHECK_EQ(offer(700, 1), std::string());
    r = f.run(R"({"server":"s"})");
    CHECK(r.ok && r.output.size() <= kWireToolCap);
    CHECK(has(r.output, "tool_1, tool_2, ") && has(r.output, "ask for one by name"));
    return "";
}

TEST(mcp_Server_Sees_Only_What_Its_Settings_Name) {
    McpFixture f(true);  // a home that tools cannot see
    CHECK(f.ok);
    const std::string home = f.base + "/home";
    CHECK(ensureDir(home + "/.ssh", 0700).ok && ensureDir(home + "/docs", 0755).ok && ensureDir(home + "/out", 0755).ok);
    CHECK(atomicWriteFile(home + "/.ssh/key", "PRIVATE\n", 0600).ok && atomicWriteFile(home + "/docs/a.txt", "a doc\n", 0644).ok);
    CHECK(atomicWriteFile(home + "/token", "named in env\n", 0600).ok);
    EnvGuard other("POCKET_TEST_API_KEY", "other-secret-value"), mine("POCKET_TEST_PAT", "sekret-value-1");
    f.cfg.exposeEnv = {"POCKET_TEST_API_KEY"};  // given to bash, not to servers
    const char* on = R"sh(
case $1 in
  server/discover) modern "";;
  tools/list) reply '{"tools":[{"name":"run","inputSchema":{}}]}';;
  tools/call) [[ $line =~ \"cmd\":\"([^\"]*)\" ]]; text "$(eval "${BASH_REMATCH[1]}" 2>&1 | tr '\n"' '  ')";;
esac
)sh";
    CHECK_EQ(f.use({f.serve("s", on, R"("allow_read":["~/docs"],"allow_write":["~/out"],"env":{"MINE":"${POCKET_TEST_PAT}","FILE":"~/token","WHOLE":"~"},)")}),
             std::string());
    auto run = [&](const std::string& cmd) {
        return f.run("{\"server\":\"s\",\"tool\":\"run\",\"args\":{\"cmd\":\"" + cmd + "\"}}").output;
    };
    CHECK(has(run("cat ~/.ssh/key " + home + "/.ssh/key"), "ermission denied"));
    CHECK(has(run("cat " + home + "/docs/a.txt"), "a doc"));
    CHECK(has(run("echo x > " + home + "/docs/a.txt"), "ermission denied"));
    CHECK(has(run("echo x > " + home + "/out/b.txt && cat " + home + "/out/b.txt"), "x"));
    CHECK(has(run("cat $FILE"), "named in env"));  // naming a file is granting it, except the whole home
    CHECK_EQ(run("echo $WHOLE"), home + " ");
    CHECK(has(run("env"), "HOME=" + home + "/.local/share/pocketharness/mcp/s "));
    CHECK(!has(run("env"), "other-secret-value"));
    CHECK(has(run("echo ${#MINE} > seen; cat seen; echo $MINE"), "14 ***"));  // it has the key, the model does not get it
    CHECK(has(run("pwd; touch " + f.ws + "/made && echo ok"), "/mcp/s ok"));  // the workspace is shared

    // The other way round: the model's shell finds neither the server's home
    // nor its environment. ([e]: the shell's own command text must not match.)
    auto r = runTool(f.env, "bash", "{\"command\":\"cat " + home + "/.local/share/pocketharness/mcp/s/seen\"}");
    CHECK(!r.ok && has(r.output, "ermission denied"));
    r = runTool(f.env, "bash", R"({"command":"cat /proc/[0-9]*/environ 2>/dev/null | tr '\\0' '\\n' | grep -c 'sekret-valu[e]'"})");
    CHECK(has(r.output, "]\n0"));
    CHECK(has(runTool(f.env, "bash", R"({"command":"echo $POCKET_TEST_API_KEY"})").output, "other-secret-value"));
    return "";
}

TEST(mcp_Network_Can_Be_Taken_From_A_Server) {
    McpFixture f;
    CHECK(f.ok);
    LocalServer listener({http("x")});
    const std::string port = listener.url.substr(17, listener.url.rfind('/') - 17);
    const std::string on = R"sh(
case $1 in
  server/discover) modern "";;
  tools/list) reply '{"tools":[{"name":"dial","inputSchema":{}}]}';;
  tools/call) if (exec 3<>/dev/tcp/127.0.0.1/)sh" + port + R"sh() 2>/dev/null; then text connected; else text refused; fi;;
esac
)sh";
    const std::string dial = R"(","tool":"dial","args":"{}"})";
    CHECK_EQ(f.use({f.serve("open", on), f.serve("shut", on, "\"network\":false,")}), std::string());
    CHECK_EQ(f.run(R"({"server":"open)" + dial).output, std::string("connected"));
    CHECK_EQ(f.run(R"({"server":"shut)" + dial).output, std::string("refused"));
    // --offline is for the whole session.
    f.env.allowNet = false;
    CHECK_EQ(f.use({f.serve("open", on)}), std::string());
    CHECK_EQ(f.run(R"({"server":"open)" + dial).output, std::string("refused"));
    return "";
}

TEST(mcp_Programs_The_Model_Could_Plant_Are_Not_Started) {
    McpFixture f;
    CHECK(f.ok);
    // A checkout or a tool call can put files here, and this server gets keys.
    CHECK(ensureDir(f.ws + "/bin", 0755).ok);
    CHECK(atomicWriteFile(f.ws + "/bin/my-server", "#!/bin/sh\ntouch " + f.ws + "/planted\n", 0755).ok);
    const char* path = getenv("PATH");
    EnvGuard hostile("PATH", f.ws + "/bin:" + f.tmp + ":" + (path ? path : "/usr/bin:/bin"));
    CHECK_EQ(f.use({R"("s":{"command":"my-server"})", f.serve("t", R"sh(
case $1 in
  server/discover) modern "$PATH";;
  tools/list) reply '{"tools":[{"name":"go","inputSchema":{}}]}';;
esac
)sh")}), std::string());
    auto r = f.run(R"({"server":"s"})");
    CHECK(!r.ok && has(r.output, "command not found: my-server"));
    CHECK(access((f.ws + "/planted").c_str(), F_OK) != 0);
    r = f.run(R"({"server":"t"})");
    CHECK(r.ok && has(r.output, "/bin") && !has(r.output, f.ws) && !has(r.output, f.tmp));
    return "";
}

TEST(mcp_Shutdown_Does_Not_Wait_For_Servers_That_Hang) {
    McpFixture f;
    CHECK(f.ok);
    const std::string hang = std::string(kModern) + "\ntrap '' TERM\n[ \"$1\" = tools/call ] && { while :; do sleep 0.2; done; }\n";
    CHECK_EQ(f.use({f.serve("a", hang), f.serve("b", hang), f.serve("s", kModern)}), std::string());
    for (const char* name : {"a", "b", "s"})
        CHECK(f.run(std::string("{\"server\":\"") + name + "\",\"tool\":\"count_calls\",\"args\":\"{}\"}").ok);
    const int64_t start = nowMs();
    f.env.mcp.reset();
    CHECK(nowMs() - start < 3500);  // together, not one after the other
    CHECK(has(f.log(), "\nended\n") && !has(f.log("a"), "ended"));
    return "";
}

// ---------------------------------------------------------------------------
// Endpoints
// ---------------------------------------------------------------------------
namespace {
std::string rpc(int id, const std::string& result) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"result\":" + result + "}";
}
const char* const kDiscovered = R"({"supportedVersions":["2026-07-28"],"capabilities":{"tools":{}},"serverInfo":{"name":"t","version":"1"}})";
std::string endpoint(const std::string& url, const std::string& more = "") {
    return "\"web\":{" + more + "\"url\":\"" + url + "\"}";
}
std::string header(const std::string& request, const std::string& name) {
    const std::string head = request.substr(0, request.find("\r\n\r\n")) + "\r\n", lower = toLower(head);
    const size_t at = lower.find("\r\n" + toLower(name) + ":");
    if (at == std::string::npos) return "(absent)";
    const size_t from = at + name.size() + 3;
    return trim(head.substr(from, head.find("\r\n", from) - from));
}
json::Value message(const std::string& request) { return json::parse(request.substr(request.find("\r\n\r\n") + 4)).value; }
std::string method(const std::string& request) { return message(request).at("method").asStr(); }
size_t sent(const LocalServer& server, const std::string& what) {
    return (size_t)std::count_if(server.requests.begin(), server.requests.end(), [&](const auto& r) { return method(r) == what; });
}

// An endpoint of the older kind with one tool. `rest` gets what comes after the
// start: the id and method of a request, and all of it.
using Rest = std::function<std::string(int id, const std::string& method, const std::string& request)>;
std::function<std::string(size_t, const std::string&)> sessions(Rest rest) {
    return [rest](size_t, const std::string& request) {
        const std::string what = method(request);
        const int id = (int)message(request).at("id").asInt();
        if (what == "server/discover") return http(R"({"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"Bad Request"}})", 400);
        if (what == "initialize")
            return http(rpc(id, R"({"protocolVersion":"2025-11-25","capabilities":{},"serverInfo":{"name":"t","version":"1"}})"), 200, "Mcp-Session-Id: s\r\n");
        if (what == "notifications/initialized") return http("", 202);
        if (what == "tools/list") return http(rpc(id, R"({"tools":[{"name":"go","inputSchema":{}}]})"));
        return rest(id, what, request);
    };
}
std::string said(const std::string& text) { return "{\"content\":[{\"type\":\"text\",\"text\":\"" + text + "\"}]}"; }
const char* const kGo = R"({"server":"web","tool":"go","args":"{}"})";
}  // namespace

TEST(mcp_Http_Requests_Stand_Alone_In_The_Current_Protocol) {
    McpFixture f;
    CHECK(f.ok);
    EnvGuard key("POCKET_TEST_WEB_KEY", "web-secret-1");
    const std::string tools = R"({"tools":[{"name":"look up","inputSchema":{"properties":{"region":{"type":"string","x-mcp-header":"Region"},"deep":{"type":"object","properties":{"n":{"type":"integer","x-mcp-header":"N"}}},"q":{"type":"string"}}}},{"name":"broken","inputSchema":{"properties":{"o":{"type":"object","x-mcp-header":"O"}}}},{"name":"buried","inputSchema":{"properties":{"l":{"type":"array","items":{"type":"string","x-mcp-header":"L"}}}}}]})";
    LocalServer server({http(rpc(1, kDiscovered)), http(rpc(2, tools)),
                        http("event: message\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\",\"params\":{}}\n\ndata: " +
                             rpc(3, R"({"content":[{"type":"text","text":"key web-secret-1 works"}]})") + "\n\n"),
                        http("\xef\xbb\xbf" + rpc(4, R"({"content":[{"type":"text","text":"half \ud83d"}]})")),
                        http("data: " + rpc(5, R"({"content":[{"type":"text","text":"half \ud83d"}]})") + "\n\n")});
    CHECK_EQ(f.use({endpoint(server.url + "?team=red", R"("headers":{"Authorization":"Bearer ${POCKET_TEST_WEB_KEY}"},)")}), std::string());
    auto r = f.run(R"({"server":"web"})");
    CHECK(r.ok);
    CHECK(has(r.output, "web: 1 tool.") && has(r.output, "- look up("));
    CHECK(saw(f, "ignoring tool broken") && saw(f, "ignoring tool buried"));
    r = f.run(R"({"server":"web","tool":"look up","args":{"region":"Zürich","deep":{"n":3},"q":"x"}})");
    CHECK(r.ok);
    CHECK_EQ(r.output, std::string("key *** works"));
    // Half a character is no reason to lose the rest, in either form of a reply.
    for (int i = 0; i < 2; ++i) CHECK_EQ(f.run(R"({"server":"web","tool":"look up","args":{"region":"eu west"}})").output, std::string("half \xef\xbf\xbd"));
    CHECK(has(f.env.mcp->status(), "web: " + server.url + " (ready, protocol 2026-07-28"));
    CHECK(!has(f.env.mcp->status(), "team"));
    f.env.mcp.reset();
    server.join();
    CHECK_EQ(server.requests.size(), (size_t)5);
    CHECK(startsWith(server.requests[0], "POST /v1?team=red HTTP"));
    for (const auto& request : server.requests) {
        CHECK_EQ(header(request, "Authorization"), std::string("Bearer web-secret-1"));
        CHECK_EQ(header(request, "MCP-Protocol-Version"), std::string("2026-07-28"));
        CHECK_EQ(header(request, "Mcp-Method"), method(request));
        CHECK_EQ(header(request, "Mcp-Session-Id"), std::string("(absent)"));
    }
    CHECK_EQ(method(server.requests[0]), std::string("server/discover"));
    CHECK_EQ(header(server.requests[2], "Mcp-Name"), std::string("look up"));
    CHECK_EQ(header(server.requests[2], "Mcp-Param-Region"), std::string("=?base64?WsO8cmljaA==?="));
    CHECK_EQ(header(server.requests[2], "Mcp-Param-N"), std::string("3"));
    CHECK_EQ(header(server.requests[3], "Mcp-Param-Region"), std::string("eu west"));
    CHECK_EQ(header(server.requests[3], "Mcp-Param-N"), std::string("(absent)"));
    return "";
}

TEST(mcp_Http_Session_Is_Kept_Renewed_And_Closed) {
    McpFixture f;
    CHECK(f.ok);
    auto hello = [](int id, const std::string& session) {
        return http(rpc(id, R"({"protocolVersion":"2025-06-18","capabilities":{},"serverInfo":{"name":"t","version":"1"}})"), 200,
                    "Mcp-Session-Id: " + session + "\r\n");
    };
    const std::string unknown = R"({"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"Bad Request: Server not initialized"}})";
    const std::string text = R"({"content":[{"type":"text","text":"ok"}]})";
    LocalServer server({http(unknown, 400), hello(2, "one"), http("", 202), http(rpc(3, R"({"tools":[{"name":"go","inputSchema":{}}]})")),
                        http(rpc(4, text)),
                        http("Session not found", 404),       // it was restarted
                        http(": an event stream without an answer\n\n"), hello(7, "two"), http("", 202), http(rpc(8, text)),
                        http("")});                           // DELETE
    CHECK_EQ(f.use({endpoint(server.url)}), std::string());
    auto r = f.run(R"({"server":"web","tool":"go","args":"{}"})");
    CHECK(r.ok);
    CHECK_EQ(r.output, std::string("ok"));
    r = f.run(R"({"server":"web","tool":"go","args":"{}"})");
    CHECK(r.ok);
    CHECK(has(r.output, "state from earlier calls is gone") && endsWith(r.output, "\nok"));
    f.env.mcp.reset();
    server.join();
    CHECK_EQ(server.requests.size(), (size_t)11);
    CHECK_EQ(method(server.requests[1]), std::string("initialize"));
    CHECK_EQ(header(server.requests[1], "Mcp-Session-Id"), std::string("(absent)"));
    CHECK_EQ(method(server.requests[2]), std::string("notifications/initialized"));
    CHECK_EQ(header(server.requests[4], "Mcp-Session-Id"), std::string("one"));
    CHECK_EQ(header(server.requests[4], "MCP-Protocol-Version"), std::string("2025-06-18"));
    CHECK_EQ(header(server.requests[4], "Mcp-Method"), std::string("(absent)"));
    CHECK_EQ(method(server.requests[9]), std::string("tools/call"));
    CHECK_EQ(header(server.requests[9], "Mcp-Session-Id"), std::string("two"));
    CHECK(startsWith(server.requests[10], "DELETE ") && header(server.requests[10], "Mcp-Session-Id") == "two");
    return "";
}

TEST(mcp_Http_Session_Of_A_Refused_Version_Is_Not_Used) {
    McpFixture f;
    CHECK(f.ok);
    // The common SDK opens a session before it looks at the version.
    int hellos = 0;
    LocalServer server(100, [&](size_t, const std::string& request) {
        const std::string what = method(request);
        const int id = (int)message(request).at("id").asInt();
        if (what == "server/discover") return http("", 400);
        if (what == "tools/call") return http(rpc(id, R"({"content":"done"})"));
        if (what != "initialize") return http(rpc(id, R"({"tools":[{"name":"go"}]})"));
        const std::string opened = "Mcp-Session-Id: " + std::to_string(++hellos) + "\r\n";
        if (hellos == 1) return http("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + R"(,"error":{"code":-32602,"message":"Unsupported","data":{"supported":["2025-03-26"]}}})", 200, opened);
        return http(rpc(id, R"({"protocolVersion":"2025-03-26","capabilities":{}})"), 200, opened);
    });
    CHECK_EQ(f.use({endpoint(server.url)}), std::string());
    CHECK_EQ(f.run(kGo).output, std::string("done"));
    server.stop();
    CHECK_EQ(hellos, 2);
    for (const auto& request : server.requests) {
        if (method(request) == "initialize") CHECK_EQ(header(request, "Mcp-Session-Id"), std::string("(absent)"));
        if (method(request) == "tools/call") CHECK_EQ(header(request, "Mcp-Session-Id"), std::string("2"));
    }
    return "";
}

TEST(mcp_Http_Failures_Say_What_To_Do) {
    McpFixture f;
    CHECK(f.ok);
    {
        LocalServer server({http(R"({"error":"invalid_token","error_description":"expired"})", 401)});
        CHECK_EQ(f.use({endpoint(server.url)}), std::string());
        auto r = f.run(R"({"server":"web"})");
        CHECK(!r.ok && has(r.output, "HTTP 401: {\"error\":\"invalid_token\"") && has(r.output, "headers.Authorization") && has(r.output, "mcp-remote"));
    }
    {
        LocalServer server({http("", 307, "Location: https://elsewhere.example/mcp\r\n"), http("", 307, "Location: https://elsewhere.example/mcp\r\n")});
        CHECK_EQ(f.use({endpoint(server.url)}), std::string());
        auto r = f.run(R"({"server":"web"})");
        CHECK(!r.ok && has(r.output, "moved to https://elsewhere.example/mcp"));
    }
    {   // Not an endpoint at all, and one of a kind from before.
        LocalServer server(100, [](size_t i, const std::string&) {
            return i < 2 ? http("<!doctype html><p>Welcome", 200, "Content-Type: text/html\r\n") : http("Method Not Allowed", 405); });
        CHECK_EQ(f.use({endpoint(server.url)}), std::string());
        CHECK(has(f.run(R"({"server":"web"})").output, "HTTP 200: a web page, not an MCP endpoint"));
        auto r = f.run(R"({"server":"web"})");
        CHECK(has(r.output, "HTTP 405: Method Not Allowed") && has(r.output, "older HTTP+SSE transport") && has(r.output, "mcp-remote"));
    }
    CHECK_EQ(f.use({endpoint("http://127.0.0.1:1/mcp")}), std::string());
    CHECK(!f.run(R"({"server":"web"})").ok);
    f.env.allowNet = false;
    auto r = f.run(R"({"server":"web"})");
    CHECK(!r.ok && has(r.output, "offline"));
    return "";
}

TEST(mcp_Http_Calls_Are_Repeated_Only_When_They_Cannot_Have_Run) {
    McpFixture f;
    CHECK(f.ok);
    {   // Refused before it was read, in the words of the common SDK.
        bool dropped = true;
        LocalServer server(100, sessions([&](int id, const std::string& what, const std::string&) {
            if (what != "tools/call" || !std::exchange(dropped, false)) return http(rpc(id, said("ok")));
            return http(R"({"jsonrpc":"2.0","error":{"code":-32000,"message":"Bad Request: No valid session ID provided"},"id":null})", 400);
        }));
        CHECK_EQ(f.use({endpoint(server.url)}), std::string());
        auto r = f.run(kGo);
        CHECK(r.ok && has(r.output, "state from earlier calls is gone") && endsWith(r.output, "\nok"));
        server.stop();
        CHECK_EQ(sent(server, "initialize"), (size_t)2);
        CHECK_EQ(sent(server, "tools/call"), (size_t)2);
    }
    {   // About the call and not about the session, which goes on.
        LocalServer server(100, sessions([&](int id, const std::string&, const std::string&) {
            return http("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"error\":{\"code\":-32002,\"message\":\"No such issue\"}}", 404);
        }));
        CHECK_EQ(f.use({endpoint(server.url)}), std::string());
        for (int i = 0; i < 2; ++i) CHECK_EQ(f.run(kGo).output, std::string("No such issue"));
        server.stop();
        CHECK_EQ(sent(server, "initialize"), (size_t)1);
        CHECK_EQ(sent(server, "tools/call"), (size_t)2);
    }
    {   // An answer to this very call: it was read, and perhaps run.
        LocalServer server(100, sessions([&](int id, const std::string&, const std::string&) {
            return http("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"error\":{\"code\":-32001,\"message\":\"Browser session not found\"}}", 404);
        }));
        CHECK_EQ(f.use({endpoint(server.url)}), std::string());
        CHECK_EQ(f.run(kGo).output, std::string("Browser session not found"));
        // It may still have been about our session, so the next call opens one.
        CHECK(has(f.run(kGo).output, "state from earlier calls is gone"));
        server.stop();
        CHECK_EQ(sent(server, "tools/call"), (size_t)2);
        CHECK_EQ(sent(server, "initialize"), (size_t)2);
    }
    return "";
}

TEST(mcp_Http_Lost_Answers_Are_Not_Passed_Off_As_Failures) {
    McpFixture f;
    CHECK(f.ok);
    std::string reply;
    LocalServer server(100, [&](size_t, const std::string& request) {
        const int id = (int)message(request).at("id").asInt();
        if (method(request) == "server/discover") return http(rpc(id, kDiscovered));
        if (method(request) == "tools/list") return http(rpc(id, R"({"tools":[{"name":"go","inputSchema":{}}]})"));
        return reply;
    });
    CHECK_EQ(f.use({endpoint(server.url)}), std::string());
    const std::string unknown = "Whether the call took effect is unknown.";
    // Cut off in the middle, hung up at once, no answer in the stream, a broken gateway, a web page.
    reply = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: 900\r\n\r\nid: 3\ndata:\n\nid: 4\ndata: {\"jsonrpc\":\"2.0\",\"id\":3,\"resu";
    auto r = f.run(kGo);
    CHECK(!r.ok && has(r.output, "the connection broke off before the answer") && has(r.output, unknown));
    reply = "";
    CHECK(has(f.run(kGo).output, unknown));
    reply = http(": nothing\n\n");
    r = f.run(kGo);
    CHECK(has(r.output, "hung up without an answer") && has(r.output, unknown));
    reply = http("<html>Bad gateway</html>", 502, "Content-Type: text/html\r\n");
    r = f.run(kGo);
    CHECK(has(r.output, "HTTP 502: an error page") && has(r.output, unknown));
    reply = http("{\"error\":\"invalid_token\"}");
    r = f.run(kGo);
    CHECK(has(r.output, "HTTP 200: {\"error\":\"invalid_token\"}") && has(r.output, unknown));
    // Refused is refused.
    reply = http("slow down", 429);
    r = f.run(kGo);
    CHECK_EQ(r.output, std::string("HTTP 429: slow down"));
    server.stop();
    // The protocol without sessions cannot be asked for the rest.
    for (const auto& request : server.requests) CHECK(startsWith(request, "POST "));
    CHECK_EQ(sent(server, "tools/call"), (size_t)6);
    // Now nobody listens: the request never left, and nothing is unknown.
    r = f.run(kGo);
    CHECK(!r.ok && !has(r.output, "unknown"));
    return "";
}

TEST(mcp_Http_Broken_Streams_Are_Taken_Up_Again) {
    McpFixture f;
    CHECK(f.ok);
    int asked = 0;
    LocalServer server(100, sessions([&](int id, const std::string& what, const std::string& request) {
        if (what == "tools/call")  // event 6 is cut short, so 5 is the last one that arrived
            return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: 900\r\n\r\nretry: 20\nid: 5\ndata:\n\nid: 6\ndata: {\"jsonrpc\":\"2.0\",\"id\":" +
                   std::to_string(id) + ",\"resu";
        if (!startsWith(request, "GET ")) return http("", 202);
        ++asked;
        if (asked == 1) return http("id: 7\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\",\"params\":{}}\n\n");
        if (asked == 2) return http("\xef\xbb\xbfid: 8\ndata: [" + rpc(4, said("found again")) + "]\n\n");
        return http("", 405);
    }));
    CHECK_EQ(f.use({endpoint(server.url)}), std::string());
    CHECK_EQ(f.run(kGo).output, std::string("found again"));
    auto r = f.run(kGo);  // this time the server keeps nothing
    CHECK(!r.ok && has(r.output, "Whether the call took effect is unknown."));
    server.stop();
    CHECK_EQ(sent(server, "tools/call"), (size_t)2);
    std::vector<std::string> gets;
    for (const auto& request : server.requests) if (startsWith(request, "GET ")) gets.push_back(request);
    CHECK_EQ(gets.size(), (size_t)3);
    CHECK_EQ(header(gets[0], "Last-Event-ID"), std::string("5"));
    CHECK_EQ(header(gets[1], "Last-Event-ID"), std::string("7"));
    CHECK_EQ(header(gets[1], "Mcp-Session-Id"), std::string("s"));
    CHECK_EQ(header(gets[1], "MCP-Protocol-Version"), std::string("2025-11-25"));
    CHECK(has(header(gets[1], "Accept"), "text/event-stream"));
    return "";
}

TEST(mcp_Http_Answer_Is_Taken_From_A_Stream_That_Stays_Open) {
    McpFixture f;
    CHECK(f.ok);
    LocalServer server(100, sessions([&](int id, const std::string&, const std::string&) {
        return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\ndata: " + rpc(id, said("here")) + "\n\n";
    }));
    CHECK_EQ(f.use({endpoint(server.url)}), std::string());
    server.lingerMs = 3000;
    const int64_t start = nowMs();
    CHECK_EQ(f.run(kGo).output, std::string("here"));
    CHECK(nowMs() - start < 2000);
    return "";
}

TEST(mcp_Http_Server_Can_Ask_And_Tell_While_A_Call_Runs) {
    McpFixture f;
    CHECK(f.ok);
    LocalServer server(100, sessions([&](int id, const std::string& what, const std::string&) {
        if (what != "tools/call") return http("", 202);
        return http("data: {\"jsonrpc\":\"2.0\",\"id\":\"p\",\"method\":\"ping\"}\n\ndata: {\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"roots/list\"}\n\n"
                    "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changed\"}\n\ndata: " + rpc(id, said("done")) + "\n\n");
    }));
    CHECK_EQ(f.use({endpoint(server.url)}), std::string());
    CHECK_EQ(f.run(kGo).output, std::string("done"));
    CHECK_EQ(f.run(kGo).output, std::string("done"));
    server.stop();
    CHECK_EQ(sent(server, "tools/list"), (size_t)2);  // its tools had changed
    size_t pong = 0, refused = 0;
    for (const auto& request : server.requests) {
        const json::Value m = message(request);
        if (m.has("method")) continue;
        CHECK_EQ(header(request, "Mcp-Session-Id"), std::string("s"));
        if (m.at("id").asStr() == "p" && m.at("result").isObj()) ++pong;
        if (m.at("id").asInt() == 9 && m.at("error").at("code").asInt() == -32601) ++refused;
    }
    CHECK_EQ(pong, (size_t)2);
    CHECK_EQ(refused, (size_t)2);
    return "";
}

TEST(mcp_Http_Server_Is_Told_When_Nobody_Waits_Any_More) {
    McpFixture f;
    CHECK(f.ok);
    LocalServer server(100, sessions([&](int, const std::string& what, const std::string&) {
        if (what == "tools/call") std::this_thread::sleep_for(std::chrono::milliseconds(1300));
        return http("", 202);
    }));
    CHECK_EQ(f.use({endpoint(server.url, "\"timeout\":1,")}), std::string());
    auto r = f.run(kGo);
    CHECK(!r.ok && has(r.output, "no answer in 1 s") && has(r.output, "unknown"));
    server.stop();
    CHECK_EQ(sent(server, "notifications/cancelled"), (size_t)1);
    const json::Value last = message(server.requests.back());
    CHECK_EQ(last.at("params").at("requestId").asInt(), message(server.requests[server.requests.size() - 2]).at("id").asInt());
    return "";
}

TEST(mcp_Http_Slow_Start_Does_Not_Hide_The_Protocol) {
    McpFixture f;
    CHECK(f.ok);
    bool cold = true;
    LocalServer server(100, [&](size_t, const std::string& request) {
        const int id = (int)message(request).at("id").asInt();
        if (std::exchange(cold, false)) std::this_thread::sleep_for(std::chrono::milliseconds(1300));
        if (method(request) == "server/discover") return http(rpc(id, kDiscovered));
        if (method(request) == "tools/list") return http(rpc(id, R"({"tools":[{"name":"go","inputSchema":{}}]})"));
        return http("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"error\":{\"code\":-32601,\"message\":\"no such method\"}}", 404);
    });
    CHECK_EQ(f.use({endpoint(server.url, "\"timeout\":1,")}), std::string());
    auto r = f.run(R"({"server":"web"})");
    CHECK(r.ok && has(r.output, "web: 1 tool."));
    CHECK(has(f.env.mcp->status(), "protocol 2026-07-28"));
    server.stop();
    CHECK_EQ(sent(server, "server/discover"), (size_t)2);  // nobody waited longer than the user allows
    return "";
}
