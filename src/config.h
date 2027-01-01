// PocketHarness - configuration: one user config + optional project config.
// Providers are data (wire protocols), not vendor classes.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "common.h"
#include "json.h"

namespace pocket {

// Filesystem locations. Source code lives in ~/src/pocketharness; everything
// below is runtime/config state in hidden dirs.
std::string userConfigDir();    // ~/.config/pocketharness
std::string userConfigPath();   // ~/.config/pocketharness/config.json
std::string stateDir();         // ~/.local/share/pocketharness
std::string sessionDir();       // ~/.local/share/pocketharness/sessions
std::string globalSkillDir();   // ~/.config/pocketharness/skills
std::string userSystemPath();   // ~/.config/pocketharness/system.md (optional override)
std::string projectSystemPath(const std::string& workspace);  // <ws>/.pocket/system.md
std::string projectDir(const std::string& workspace);  // <ws>/.pocket
std::string projectConfigPath(const std::string& workspace);
std::string projectSkillDir(const std::string& workspace);
std::string bundledSkillDir();  // ~/.local/share/pocketharness/skills (make install)
std::string userRolesPath();    // ~/.config/pocketharness/roles.json (/models writes it)
std::string userEnvPath();      // ~/.config/pocketharness/env (KEY=value, 0600)

// Reasoning levels as they go over the wire, weakest first.
inline const std::vector<std::string> kEffortLevels = {"none", "minimal", "low", "medium", "high", "xhigh", "max"};

// Protocol differences stay data, not vendor classes. Overrides are explicit.
struct ModelOptions {
    long maxTokens = 8192;
    std::string reasoning = "auto";  // auto|effort|budget|adaptive|none
    std::string tokenParameter = "max_tokens";
    bool streamUsage = true;
    bool promptCache = true;
    // Always send cache_control blocks. Without this they go only to endpoints
    // known to need them; set it for a gateway pocket cannot recognize.
    bool explicitCache = false;
    std::string cacheTtl{};  // "" = provider default (5 minutes for Claude), "1h"
    // Catalog-derived (OpenRouter): how to honor thinking=off. "" sends
    // nothing, "disable" turns reasoning off, else a mandatory reasoner's
    // lowest effort (such models otherwise default to high/max effort).
    std::string thinkOff{};
    std::string efforts{};  // learned: the only reasoning levels accepted, "low,medium,high"
    bool thinkingDisplay = true;  // learned: false where thinking.display is unknown
    bool cacheOptOut = true;      // learned: false where prompt_cache_options is unknown
    long maxOutput = 0;     // most tokens the model can reply with, published or learned; 0 unknown
    json::Value body{};  // extra request fields, merged last; null removes one
    // USD per 1M tokens, -1 unknown. Config wins over the catalog.
    double inPrice = -1, outPrice = -1, cacheReadPrice = -1, cacheWritePrice = -1;
};

using NamedValues = std::vector<std::pair<std::string, std::string>>;

struct ProviderCfg {
    std::string name;
    std::string protocol = "openai";  // "openai" | "anthropic" | "codex"
    std::string baseUrl;
    std::string keyEnv;  // env var holding the API key (never the key itself)
    // Extra request headers and URL query parameters. A header set to "" drops
    // the one pocket would send. Values may name secrets as ${ENV_VAR}: those
    // are expanded per request and, like keys, only ever reach curl's private
    // config file.
    NamedValues headers{}, query{};
    std::string authHeader{};  // "" = protocol default; "Authorization" sends "Bearer <key>"
    // How this endpoint pins a conversation to the machine holding its warm
    // cache: a body field ("prompt_cache_key"), "header:Name", or "none".
    // "" = what is documented for the host (see sessionKeyOf).
    std::string sessionKey{};
    long timeoutSec = 600;    // longest single model request
    ModelOptions defaults{};  // starting point for every model of this provider
};

struct ModelCfg {
    std::string alias;      // short name, e.g. "glm"
    std::string provider;   // provider name
    std::string model;      // wire model id
    std::string routing;    // e.g. "deepinfra" for OpenRouter order ("" = auto)
    long context = 200000;  // context window tokens (guess unless contextSet)
    bool contextSet = false;  // true only when "context" appears in config
    ModelOptions options{};
};

// One entry of "mcpServers": a program to start, or an endpoint to call.
struct McpServer {
    std::string name;
    std::string description;           // tells the model what the server is for
    std::string command;               // program name or absolute path
    std::vector<std::string> args;
    NamedValues env;                   // values may hold ${ENV_VAR} references
    std::string cwd;                   // "" = its private home, "." = the workspace
    std::string url;
    NamedValues headers;               // like env
    std::vector<std::string> tools;    // glob patterns of the tools offered; empty = all
    std::vector<std::string> autoApprove;  // same, for destructive tools that need no question
    std::vector<std::string> allowRead, allowWrite;  // beyond what every tool process gets
    bool network = true;
    long timeoutSec = 120;             // per request
};

struct Config {
    std::string defaultModel;  // model spec, e.g. "orcarouter:glm-5.3-flash"
    std::string thinking = "adaptive";  // per-round level, see Agent::effectiveThinking
    std::vector<ProviderCfg> providers;
    std::vector<ModelCfg> models;
    // Security-relevant knobs. Only the USER config may grant authority;
    // project config values for these are ignored (see config.cpp).
    bool toolNetwork = true;  // model tools may use the network unless denied
    int bashTimeoutSec = 120;
    int maxRounds = 100;  // model<->tool rounds per user turn before stopping
    long outputLimitBytes = 262144;  // 256 KiB per tool result
    // Disk safety for tool commands, in GiB (0 disables that check): a runaway
    // writer must never fill the user's disk.
    int diskBudgetGb = 40;   // free space one bash command may consume
    int diskReserveGb = 10;  // stop writers once free space is below this
    int maxFileGb = 32;      // RLIMIT_FSIZE: largest file a tool process may write
    std::vector<std::string> allowRead;
    std::vector<std::string> allowWrite;
    std::vector<std::string> exposeEnv;
    std::vector<McpServer> mcpServers;  // by name; user config only
    // Model roles: main (default), fast (summaries, judging), fallback (on
    // provider failure), review (the overseer council). Values are specs.
    std::map<std::string, std::string> roles;
    // Shell hooks run in the same sandbox as the bash tool. Events:
    // post_edit ({file} = changed path), pre_bash ({cmd}),
    // post_bash ({cmd}, {ok}, {result} = bounded outcome), stop (end of turn),
    // goal_done (before a goal may be certified; a failure sends the agent back to work).
    std::map<std::string, std::vector<std::string>> hooks;
    bool review = true;    // overseer reviews changed work before a turn ends
    bool autonomy = true;  // nudge models that stop early or ask permission
    bool jev = true;       // OpenRouter Jev judge (when OPENROUTER_API_KEY is set)
    long workingContextTokens = 96000;  // soft summary checkpoint; 0 keeps only the model's hard window
    struct LocalLm {       // optional llama.cpp judge, started on demand
        std::string server, model, keyFile;
        int port = 18735, threads = 4, ctx = 4096;
    } localLm;
};

struct ResolvedModel {
    ProviderCfg provider;
    std::string model;    // wire model id
    std::string routing;  // "" = automatic
    long context = 200000;
    std::string spec;     // canonical spec string for display/state
    ModelOptions options{};
};

bool validThinking(const std::string& level);

// Load user config (missing file => built-in defaults) then overlay the
// project config's NON-security keys. Precise errors on invalid JSON.
Result<Config> loadConfig(const std::string& workspace);
// Keys in a config document that nothing reads, each with the closest known
// spelling. A typo must not silently leave a default in force.
std::vector<std::string> unknownConfigKeys(const json::Value& config);

// Resolve "alias" | "provider:model" | "provider:model@routing" | "" (default).
// "@routing" names an upstream on OpenRouter only; elsewhere '@' belongs to the
// model id (Cloudflare "@cf/...", Vertex "model@date").
Result<ResolvedModel> resolveModel(const Config& cfg, const std::string& spec);

// True when an alias pins an explicit context for this provider+model id
// (explicit config wins over dynamic /models lookup).
bool hasExplicitContext(const Config& cfg, const std::string& provider,
                        const std::string& model);

// Effective session pin for a provider ("" = none): explicit config, else what
// the host documents, whatever the provider entry is called.
std::string sessionKeyOf(const ProviderCfg& p);
bool isOpenRouter(const ProviderCfg& p);
bool isOpenAi(const ProviderCfg& p);  // OpenAI's own API, not merely its protocol
// True when url's host is `domain` or below it.
bool urlHostIs(const std::string& url, std::string_view domain);
// Replace ${NAME} with environment values. Err names the missing variable; a
// value never appears in an error. `used` collects what was put in, by name.
Result<std::string> expandEnvRefs(const std::string& value, NamedValues* used = nullptr);
// True for a setting that by its name holds a credential. Switches, numbers
// and paths do not, whatever they are called (MAX_TOKENS, TOKEN_FILE).
bool holdsCredential(const std::string& name, const std::string& value);
// Values that belong in no error, log or model context, though a server may
// repeat them: gathered as ${NAME}s are replaced.
struct Secrets {
    std::vector<std::string> values{};
    void add(const std::string& setting, const NamedValues& used);  // those that are, by name or looks
    std::string hide(std::string text) const;                       // each as ***
};

// True for plain-http loopback URLs (local daemons: LM Studio, Ollama,
// llama.cpp). Loopback providers need no API key: nothing secret crosses
// a trust boundary when the server is on this machine.
bool isLoopbackHttp(const std::string& url);

// Built-in provider defaults used when no user config exists.
Config defaultConfig();

// Persist one role -> spec in roles.json (user config dir, 0600).
VoidResult saveRole(const std::string& role, const std::string& spec);
// Credential-free settings for recursive Pocket processes in their fake HOME.
VoidResult stageChildConfig(const Config& cfg, const std::string& childHome);

// Load KEY=value / export KEY=value lines from the user env file into the
// process environment (never overriding). Refused unless owned by the user
// and not group/world accessible. Returns the number of keys loaded.
int loadEnvFile(const std::string& path);

}  // namespace pocket
