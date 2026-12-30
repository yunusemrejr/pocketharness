// PocketHarness - configuration implementation.
#include "config.h"

#include <arpa/inet.h>
#include <algorithm>
#include <cmath>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sandbox.h"

namespace pocket {

std::string userConfigDir() { return homeDir() + "/.config/pocketharness"; }
std::string userConfigPath() { return userConfigDir() + "/config.json"; }
std::string stateDir() { return homeDir() + "/.local/share/pocketharness"; }
std::string sessionDir() { return stateDir() + "/sessions"; }
std::string globalSkillDir() { return userConfigDir() + "/skills"; }
std::string userSystemPath() { return userConfigDir() + "/system.md"; }
std::string projectSystemPath(const std::string& workspace) {
    return projectDir(workspace) + "/system.md";
}
std::string projectDir(const std::string& workspace) { return workspace + "/.pocket"; }
std::string bundledSkillDir() { return stateDir() + "/skills"; }
std::string userRolesPath() { return userConfigDir() + "/roles.json"; }
std::string userEnvPath() { return userConfigDir() + "/env"; }
std::string projectConfigPath(const std::string& workspace) {
    return projectDir(workspace) + "/config.json";
}
std::string projectSkillDir(const std::string& workspace) {
    return projectDir(workspace) + "/skills";
}

Config defaultConfig() {
    Config c;
    c.defaultModel = "orcarouter:z-ai/glm-5.3-flash";
    // Wire protocols are code; vendors are data. Every endpoint below is
    // OpenAI-compatible unless marked, and needs only its key in the env.
    c.providers = {
        {"orcarouter", "openai", "https://api.orcarouter.ai/v1", "ORCAROUTER_API_KEY"},
        {"openrouter", "openai", "https://openrouter.ai/api/v1", "OPENROUTER_API_KEY"},
        {"deepseek", "openai", "https://api.deepseek.com/v1", "DEEPSEEK_API_KEY"},
        {"friendli", "openai", "https://api.friendli.ai/serverless/v1", "FRIENDLI_API_KEY"},
        {"together", "openai", "https://api.together.xyz/v1", "TOGETHER_API_KEY"},
        {"deepinfra", "openai", "https://api.deepinfra.com/v1/openai", "DEEPINFRA_API_KEY"},
        {"cerebras", "openai", "https://api.cerebras.ai/v1", "CEREBRAS_API_KEY"},
        {"groq", "openai", "https://api.groq.com/openai/v1", "GROQ_API_KEY"},
        {"mistral", "openai", "https://api.mistral.ai/v1", "MISTRAL_API_KEY"},
        {"xai", "openai", "https://api.x.ai/v1", "XAI_API_KEY"},
        {"gemini", "openai", "https://generativelanguage.googleapis.com/v1beta/openai", "GEMINI_API_KEY"},
        {"nvidia", "openai", "https://integrate.api.nvidia.com/v1", "NVIDIA_API_KEY"},
        {"fireworks", "openai", "https://api.fireworks.ai/inference/v1", "FIREWORKS_API_KEY"},
        {"moonshot", "openai", "https://api.moonshot.ai/v1", "MOONSHOT_API_KEY"},
        {"zai", "openai", "https://api.z.ai/api/paas/v4", "ZAI_API_KEY"},
        {"agnes", "openai", "https://apihub.agnes-ai.com/v1", "AGNES_API_KEY"},
        {"atria", "openai", "https://api.atria-asi.ai/v1", "ATRIA_API_KEY"},
        {"longcat", "openai", "https://api.longcat.chat/openai/v1", "LONGCAT_API_KEY"},
        {"ollama-cloud", "openai", "https://ollama.com/v1", "OLLAMA_API_KEY"},
        {"qwen", "openai", "https://token-plan.ap-southeast-1.maas.aliyuncs.com/compatible-mode/v1", "QWEN_API_KEY"},
        {"runinfra", "openai", "https://api.runinfra.ai/v1", "RUNINFRA_API_KEY"},
        {"streamlake", "openai", "https://vanchin.streamlake.ai/api/gateway/coding/v1", "STREAMLAKE_API_KEY"},
        {"xiaomi", "openai", "https://token-plan-sgp.xiaomimimo.com/v1", "XIAOMI_TOKEN_PLAN_SGP_API_KEY"},
        {"stepfun", "openai", "https://api.stepfun.ai/step_plan/v1", "STEPFUN_API_KEY"},
        {"kimi-coding", "anthropic", "https://api.kimi.com/coding/v1", "KIMI_API_KEY"},
        {"minimax", "anthropic", "https://api.minimax.io/anthropic/v1", "MINIMAX_API_KEY"},
        {"minimax-plan", "openai", "https://api.minimax.io/v1", "MINIMAX_TOKEN_PLAN_API_KEY"},
        {"anthropic", "anthropic", "https://api.anthropic.com/v1", "ANTHROPIC_API_KEY"},
        {"openai", "openai", "https://api.openai.com/v1", "OPENAI_API_KEY"},
        {"codex", "codex", "https://chatgpt.com/backend-api", ""},  // ChatGPT login (~/.codex/auth.json)
        {"ollama", "openai", "http://127.0.0.1:11434/v1", ""},
        {"lmstudio", "openai", "http://127.0.0.1:1234/v1", ""},
        {"llamacpp", "openai", "http://127.0.0.1:8080/v1", ""},
    };
    for (auto& p : c.providers)
        if (p.name == "openai") p.defaults.tokenParameter = "max_completion_tokens";
    // Built-in ids + windows verified against live provider /models listings
    // and the OpenRouter catalog (ids must exist; windows must match).
    c.models = {
        {"glm", "orcarouter", "z-ai/glm-5.3-flash", "", 1310720, true},
        {"deepseek", "deepseek", "deepseek-flash", "", 1048576, true},
        {"codex", "codex", "gpt-5.5", "", 272000, true},
    };
    return c;
}

bool isLoopbackHttp(const std::string& u) {
    if (!startsWith(u, "http://")) return false;
    std::string host = u.substr(7, u.find('/', 7) - 7);
    if (host.empty()) return false;
    if (host.find_first_of("@?#\\ \t\r\n") != std::string::npos) return false;
    size_t end = host[0] == '[' ? host.find(']') + 1 : host.find(':');
    if (end != std::string::npos && end < host.size()) {
        std::string port = host.substr(end);
        if (port.size() < 2 || port[0] != ':' ||
            port.substr(1).find_first_not_of("0123456789") != std::string::npos ||
            port.size() > 6 || std::stol(port.substr(1)) > 65535) return false;
        host.resize(end);
    }
    if (host == "localhost" || host == "[::1]") return true;
    struct in_addr addr{};
    return inet_pton(AF_INET, host.c_str(), &addr) == 1 && (ntohl(addr.s_addr) >> 24) == 127;
}

bool urlHostIs(const std::string& url, std::string_view domain) {
    size_t at = url.find("://");
    if (at == std::string::npos) return false;
    std::string host = toLower(url.substr(at + 3, url.find_first_of(":/", at + 3) - at - 3));
    return host == domain || endsWith(host, "." + std::string(domain));
}

bool isOpenRouter(const ProviderCfg& p) { return p.name == "openrouter" || urlHostIs(p.baseUrl, "openrouter.ai"); }
bool isOpenAi(const ProviderCfg& p) { return p.name == "openai" || urlHostIs(p.baseUrl, "openai.com"); }

std::string sessionKeyOf(const ProviderCfg& p) {
    if (!p.sessionKey.empty()) return p.sessionKey == "none" ? "" : p.sessionKey;
    if (p.protocol != "openai") return "";
    if (isOpenRouter(p)) return "session_id";
    if (isOpenAi(p)) return "prompt_cache_key";
    static constexpr std::pair<const char*, const char*> kDocumented[] = {
        {"moonshot.ai", "prompt_cache_key"},    {"moonshot.cn", "prompt_cache_key"},
        {"kimi.com", "prompt_cache_key"},       {"fireworks.ai", "prompt_cache_key"},
        {"x.ai", "header:x-grok-conv-id"},      {"api.cloudflare.com", "header:x-session-affinity"},
    };
    for (const auto& [host, key] : kDocumented)
        if (urlHostIs(p.baseUrl, host)) return key;
    return "";
}

bool validThinking(const std::string& t) {
    return t == "auto" || t == "off" || t == "none" || t == "minimal" || t == "low" ||
           t == "medium" || t == "high" || t == "xhigh" || t == "max" || t == "adaptive";
}

namespace {

const ProviderCfg* findProvider(const Config& c, const std::string& name) {
    for (const auto& p : c.providers)
        if (p.name == name) return &p;
    return nullptr;
}

// Inverse of resolveModel: '@' only where it would be read back as routing.
std::string specOf(const ProviderCfg& p, const std::string& model, const std::string& routing) {
    return p.name + ":" + model + (routing.empty() || !isOpenRouter(p) ? "" : "@" + routing);
}

bool validEnvName(const std::string& n) {
    if (n.empty() || !(n[0] == '_' || isalpha((unsigned char)n[0]))) return false;
    for (char c : n)
        if (!(c == '_' || isalnum((unsigned char)c))) return false;
    return true;
}

// https anywhere; plain http only for loopback (local Ollama-style daemons).
bool validProviderUrl(const std::string& u) {
    if (u.find_first_of("\r\n\t \\?#") != std::string::npos || u.find('\0') != std::string::npos)
        return false;
    if (startsWith(u, "https://")) {
        std::string host = u.substr(8, u.find('/', 8) - 8);
        return !host.empty() && host.find_first_of("@?#") == std::string::npos &&
               u.find_first_of("?#") == std::string::npos;
    }
    return isLoopbackHttp(u);
}

// Keys the parsers below read, for the typo check. Anything else in a config
// file has no effect, and staying silent about it hides a misspelled setting.
const std::vector<std::string> kTopKeys = {
    "default_model", "thinking", "providers", "models", "roles", "hooks", "review", "autonomy", "jev",
    "working_context_tokens", "tool_network", "bash_timeout", "max_rounds", "output_limit", "disk_budget_gb",
    "disk_reserve_gb", "max_file_gb", "allow_read", "allow_write", "expose_env", "local_lm", "mcpServers"};
const std::vector<std::string> kOptionKeys = {"max_tokens", "reasoning", "token_parameter", "stream_usage",
                                              "prompt_cache", "cache_ttl", "body", "price"};
const std::vector<std::string> kProviderKeys = {"protocol", "base_url", "key_env", "headers", "query",
                                                "auth_header", "session_key", "timeout"};
const std::vector<std::string> kModelKeys = {"provider", "model", "routing", "context"};
const std::vector<std::string> kPriceKeys = {"input", "output", "cache_read", "cache_write"};
const std::vector<std::string> kLocalLmKeys = {"server", "model", "key_file", "port", "threads", "ctx"};
const std::vector<std::string> kMcpKeys = {"type", "command", "args", "env", "cwd", "url", "headers", "description",
                                           "tools", "autoApprove", "allow_read", "allow_write", "network", "timeout", "disabled"};

bool validHeaderName(const std::string& n) {
    return !n.empty() && n.size() <= 128 &&
           std::all_of(n.begin(), n.end(), [](unsigned char c) {
               return isalnum(c) || (c && std::string_view("!#$%&'*+-.^_`|~").find((char)c) != std::string_view::npos);
           });
}

// {"Name": "value"} pairs for request headers, query parameters and a server's
// environment. The config file is not a secret store: a credential is
// referenced as ${ENV_VAR}, which also keeps it out of the settings staged for
// recursive pocket processes.
VoidResult parseNamedValues(const json::Value& v, const std::string& who, NamedValues& dst) {
    if (!v.isObj()) return VoidResult::Err(who + " must be an object of name -> string");
    dst.clear();
    for (const auto& [name, value] : v.asObj()) {
        if (!value.isStr()) return VoidResult::Err(who + "." + name + " must be a string");
        const std::string& text = value.asStr();
        if (!validHeaderName(name)) return VoidResult::Err(who + ": invalid name \"" + name + "\"");
        if (std::any_of(text.begin(), text.end(), [](unsigned char c) { return c < 32 || c == 127; }))
            return VoidResult::Err(who + "." + name + " must not contain control characters");
        for (size_t at = text.find("${"); at != std::string::npos; at = text.find("${", at + 2)) {
            size_t end = text.find('}', at);
            if (end == std::string::npos || !validEnvName(text.substr(at + 2, end - at - 2)))
                return VoidResult::Err(who + "." + name + ": ${...} must name an environment variable");
        }
        if (holdsCredential(name, text))
            return VoidResult::Err(who + "." + name + " looks like a credential: put it in " + userEnvPath() +
                                   " and write ${ITS_NAME} here");
        dst.emplace_back(name, text);
    }
    return VoidResult::Ok();
}

// Where extra request fields hold what they may not: they reach child
// processes with the other settings, and nothing replaces ${NAME} in them.
std::string misplacedSecret(const json::Value& v, const std::string& path) {
    if (v.isStr()) {
        const std::string name = path.substr(path.rfind('.') + 1);
        const std::string& text = v.asStr();
        // prompt_cache_key and eos_token are ordinary request fields.
        const bool plain = endsWith(name, "cache_key") || (text.size() < 16 && name.find("token") != std::string::npos);
        return (!plain && holdsCredential(name, text)) || text.find("${") != std::string::npos ? path : "";
    }
    std::string found;
    for (const auto& [key, value] : v.asObj()) if (found.empty()) found = misplacedSecret(value, path + "." + key);
    for (const auto& value : v.asArr()) if (found.empty()) found = misplacedSecret(value, path);
    return found;
}

// Request options, shared by providers (defaults for all their models) and
// models. Only keys that are present change `o`.
VoidResult parseOptions(const json::Value& v, const std::string& who, ModelOptions& o) {
    auto err = [&](const std::string& text) { return VoidResult::Err(who + ": " + text); };
    if (v.has("max_tokens")) {
        double n = v.at("max_tokens").asNum(-1);
        if (n < 1 || n > 1048576 || n != std::floor(n)) return err("max_tokens must be an integer in 1..1048576");
        o.maxTokens = (long)n;
    }
    if (v.has("reasoning")) {
        std::string mode = v.at("reasoning").asStr();
        if (mode != "auto" && mode != "effort" && mode != "budget" && mode != "adaptive" && mode != "none")
            return err("reasoning must be auto/effort/budget/adaptive/none");
        o.reasoning = mode;
    }
    if (v.has("token_parameter")) {
        std::string p = v.at("token_parameter").asStr();
        if (p != "max_tokens" && p != "max_completion_tokens")
            return err("token_parameter must be max_tokens/max_completion_tokens");
        o.tokenParameter = p;
    }
    if (v.has("stream_usage")) {
        if (!v.at("stream_usage").isBool()) return err("stream_usage must be a boolean");
        o.streamUsage = v.at("stream_usage").asBool();
    }
    if (v.has("prompt_cache")) {
        const auto& mode = v.at("prompt_cache");
        if (!mode.isBool() && mode.asStr() != "explicit") return err("prompt_cache must be true, false or \"explicit\"");
        o.explicitCache = mode.isStr();
        o.promptCache = mode.isStr() || mode.asBool();
    }
    if (v.has("cache_ttl")) {
        std::string ttl = v.at("cache_ttl").asStr();
        if (ttl != "5m" && ttl != "1h") return err("cache_ttl must be \"5m\" or \"1h\"");
        o.cacheTtl = ttl == "5m" ? "" : ttl;
    }
    if (v.has("body")) {
        const auto& body = v.at("body");
        if (!body.isObj()) return err("body must be an object of extra request fields");
        if (const std::string name = misplacedSecret(body, "body"); !name.empty())
            return err(name + ": credentials and ${NAME} belong in \"headers\" or \"query\"");
        for (const char* owned : {"model", "messages", "system", "tools", "stream", "input", "instructions"})
            if (body.has(owned)) return err(std::string("body cannot set \"") + owned + "\" (pocket owns it)");
        json::Object merged = o.body.isObj() ? o.body.asObj() : json::Object{};
        for (const auto& [key, value] : body.asObj()) merged[key] = value;
        o.body = std::move(merged);
    }
    if (v.has("price")) {
        const auto& price = v.at("price");
        if (!price.isObj()) return err("price must be an object: input, output, cache_read, cache_write (USD per 1M tokens)");
        for (auto [key, dst] : {std::pair{"input", &o.inPrice}, std::pair{"output", &o.outPrice},
                                std::pair{"cache_read", &o.cacheReadPrice}, std::pair{"cache_write", &o.cacheWritePrice}}) {
            if (!price.has(key)) continue;
            double n = price.at(key).asNum(-1);
            if (n < 0 || n > 1e6) return err(std::string("price.") + key + " must be USD per 1M tokens");
            *dst = n;
        }
    }
    return VoidResult::Ok();
}

// A provider entry with base_url is a complete definition. Without it the
// entry adjusts the built-in of that name, so one setting costs one line. The
// key never follows an endpoint change implicitly: a new base_url needs its
// own key_env.
Result<ProviderCfg> parseProvider(const Config& cfg, const std::string& name, const json::Value& v) {
    const std::string who = "provider \"" + name + "\"";
    auto err = [&](const std::string& text) { return Result<ProviderCfg>::Err(who + text); };
    if (!v.isObj()) return err(" must be an object");
    if (name.empty() || name.find(':') != std::string::npos) return err(": the name must not be empty or contain ':'");
    ProviderCfg pc;
    pc.name = name;
    if (name == "openai") pc.defaults.tokenParameter = "max_completion_tokens";
    if (!v.has("base_url"))
        if (const ProviderCfg* known = findProvider(cfg, name)) pc = *known;
    if (v.has("protocol") && !v.at("protocol").asStr().empty()) pc.protocol = toLower(v.at("protocol").asStr());
    if (pc.protocol != "openai" && pc.protocol != "anthropic" && pc.protocol != "codex")
        return err(": protocol must be \"openai\", \"anthropic\" or \"codex\"");
    if (v.has("base_url")) pc.baseUrl = v.at("base_url").asStr();
    if (pc.baseUrl.empty()) return err(" needs \"base_url\"");
    if (!validProviderUrl(pc.baseUrl))
        return err(": base_url must be https, or http loopback (localhost/127./::1 for local daemons); "
                   "put URL parameters in \"query\"");
    if (v.has("key_env")) pc.keyEnv = v.at("key_env").asStr();
    if (!pc.keyEnv.empty() && !validEnvName(pc.keyEnv)) return err(": key_env must be a shell variable name");
    if (v.has("headers"))
        if (auto r = parseNamedValues(v.at("headers"), who + ".headers", pc.headers); !r.ok)
            return Result<ProviderCfg>::Err(r.error);
    if (v.has("query"))
        if (auto r = parseNamedValues(v.at("query"), who + ".query", pc.query); !r.ok)
            return Result<ProviderCfg>::Err(r.error);
    // Local daemons (LM Studio, Ollama, llama.cpp) usually run without auth;
    // a remote endpoint needs a key, or a header that carries one.
    auto carriesSecret = [](const NamedValues& values) {
        return std::any_of(values.begin(), values.end(), [](const auto& h) { return h.second.find("${") != std::string::npos; });
    };
    if (pc.keyEnv.empty() && pc.protocol != "codex" && !isLoopbackHttp(pc.baseUrl) &&
        !carriesSecret(pc.headers) && !carriesSecret(pc.query))
        return err(" needs \"key_env\"");
    if (v.has("auth_header")) {
        pc.authHeader = v.at("auth_header").asStr();
        if (!validHeaderName(pc.authHeader)) return err(": auth_header must be a header name");
    }
    if (v.has("session_key")) {
        pc.sessionKey = v.at("session_key").asStr();
        std::string bare = startsWith(pc.sessionKey, "header:") ? pc.sessionKey.substr(7) : pc.sessionKey;
        if (!validHeaderName(bare))
            return err(": session_key must be a request field, \"header:Name\" or \"none\"");
    }
    if (v.has("timeout")) {
        double n = v.at("timeout").asNum(-1);
        if (n < 1 || n > 3600 || n != std::floor(n)) return err(": timeout must be 1..3600 seconds");
        pc.timeoutSec = (long)n;
    }
    if (auto r = parseOptions(v, who, pc.defaults); !r.ok) return Result<ProviderCfg>::Err(r.error);
    return Result<ProviderCfg>::Ok(std::move(pc));
}

// The shape other MCP clients read, so the block in a server's README works as
// it stands (credentials excepted, see parseNamedValues).
Result<McpServer> parseMcpServer(const std::string& name, const json::Value& v) {
    const std::string who = "mcpServers." + name;
    auto err = [&](const std::string& text) { return Result<McpServer>::Err(who + text); };
    // The name becomes a directory and a word in the model's instructions.
    if (name.empty() || name.size() > 64 || name[0] == '.' ||
        std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 33 || c == 127 || c == '/' || c == '"'; }))
        return err(": a server name is 1..64 characters without spaces, quotes or '/', and does not start with '.'");
    if (!v.isObj()) return err(" must be an object");
    McpServer s;
    s.name = name;
    for (auto [key, dst] : {std::pair{"command", &s.command}, std::pair{"url", &s.url}, std::pair{"cwd", &s.cwd},
                            std::pair{"description", &s.description}}) {
        if (!v.has(key)) continue;
        if (!v.at(key).isStr()) return err(std::string(".") + key + " must be a string");
        *dst = trim(v.at(key).asStr());
    }
    for (auto [key, dst] : {std::pair{"args", &s.args}, std::pair{"tools", &s.tools}, std::pair{"autoApprove", &s.autoApprove},
                            std::pair{"allow_read", &s.allowRead}, std::pair{"allow_write", &s.allowWrite}}) {
        if (!v.has(key)) continue;
        const auto& list = v.at(key);
        if (!list.isArr() || !std::all_of(list.asArr().begin(), list.asArr().end(), [](const auto& e) { return e.isStr(); }))
            return err(std::string(".") + key + " must be an array of strings");
        for (const auto& e : list.asArr()) dst->push_back(e.asStr());
    }
    const std::string type = v.at("type").asStr();
    if (type == "sse")
        return err(": the old SSE transport is not supported; most servers also offer streamable HTTP, usually at /mcp "
                   "(\"type\": \"http\")");
    if (s.command.empty() == s.url.empty()) return err(" needs either \"command\" or \"url\"");
    if (!s.command.empty()) {
        // This file applies to every checkout, so a command relative to the
        // current one could only be a program the checkout chose.
        if (s.command.find('/') != std::string::npos && s.command[0] != '/' && !startsWith(s.command, "~/"))
            return err(".command must be a program name or an absolute path");
        for (const auto& arg : s.args)
            if (arg.find("${") != std::string::npos)
                return err(".args: ${...} is not expanded there, because every process can read a command line; "
                           "pass the value through \"env\"");
        if (!s.cwd.empty() && s.cwd != "." && s.cwd[0] != '/' && !startsWith(s.cwd, "~/"))
            return err(".cwd must be \".\" (the workspace) or an absolute path");
    } else if (s.url.find('#') != std::string::npos || s.url.find_first_of("\r\n\t \\") != std::string::npos ||
               !validProviderUrl(s.url.substr(0, s.url.find('?')))) {
        return err(".url must be https, or http on this machine (localhost/127./::1)");
    } else {
        std::string query = s.url.substr(std::min(s.url.size(), s.url.find('?'))) + "&";
        for (size_t at = 0, end; (end = query.find('&', at + 1)) != std::string::npos; at = end) {
            const std::string field = query.substr(at + 1, end - at - 1);
            const size_t eq = std::min(field.size(), field.find('='));
            if (holdsCredential(field.substr(0, eq), field.substr(std::min(field.size(), eq + 1))))
                return err(".url carries a credential: put it in " + userEnvPath() + " and write ${ITS_NAME} here");
        }
    }
    if (v.has("env")) {
        if (auto r = parseNamedValues(v.at("env"), who + ".env", s.env); !r.ok) return Result<McpServer>::Err(r.error);
        for (const auto& entry : s.env)
            if (!validEnvName(entry.first)) return err(".env: invalid name \"" + entry.first + "\"");
    }
    if (v.has("headers"))
        if (auto r = parseNamedValues(v.at("headers"), who + ".headers", s.headers); !r.ok)
            return Result<McpServer>::Err(r.error);
    if (v.has("network")) {
        if (!v.at("network").isBool()) return err(".network must be a boolean");
        s.network = v.at("network").asBool();
    }
    if (v.has("timeout")) {
        double n = v.at("timeout").asNum(-1);
        if (n < 1 || n > 3600 || n != std::floor(n)) return err(".timeout must be 1..3600 seconds");
        s.timeoutSec = (long)n;
    }
    return Result<McpServer>::Ok(std::move(s));
}

// Parse one config JSON object into cfg. If isProject is true, security
// authority keys are rejected (silently ignoring would hide misunderstandings
// is worse; we record a warning string instead).
VoidResult parseInto(Config& cfg, const json::Value& v, bool isProject,
                     std::string& projWarn) {
    if (!v.isObj()) return VoidResult::Err("config root must be an object");
    const auto& o = v.asObj();

    auto typeErr = [](const std::string& k, const char* want) {
        return VoidResult::Err("config key \"" + k + "\" must be " + want);
    };
    auto integer = [](const json::Value& v) {
        double n = v.asNum(-1);
        return n == std::floor(n) ? v.asInt(-1) : -1L;
    };

    if (v.has("default_model")) {
        if (!o.at("default_model").isStr()) return typeErr("default_model", "a string");
        cfg.defaultModel = o.at("default_model").asStr();
    }
    if (v.has("thinking")) {
        if (!o.at("thinking").isStr()) return typeErr("thinking", "a string");
        std::string t = toLower(o.at("thinking").asStr());
        if (!validThinking(t))
            return VoidResult::Err("invalid thinking level (adaptive/auto/off/none/minimal/low/medium/high/xhigh/max)");
        cfg.thinking = t;
    }
    if (v.has("providers")) {
        // Provider endpoints control where keys are sent: a hostile checkout
        // must never be able to redirect them. User config only.
        if (isProject) {
            projWarn += "ignoring project config key \"providers\" (user config only: "
                        "endpoints decide where API keys go)\n";
        } else {
            const auto& p = o.at("providers");
            if (!p.isObj()) return typeErr("providers", "an object");
            for (const auto& [name, entry] : p.asObj()) {
                auto parsed = parseProvider(cfg, name, entry);
                if (!parsed.ok) return VoidResult::Err(parsed.error);
                // Built-in aliases of this provider follow its new defaults.
                for (auto& m : cfg.models)
                    if (m.provider == name) m.options = parsed.value.defaults;
                auto known = std::find_if(cfg.providers.begin(), cfg.providers.end(),
                                          [&](const ProviderCfg& e) { return e.name == name; });
                if (known != cfg.providers.end()) *known = std::move(parsed.value);
                else cfg.providers.push_back(std::move(parsed.value));
            }
        }
    }
    if (v.has("models")) {
        const auto& m = o.at("models");
        if (!m.isObj()) return typeErr("models", "an object");
        for (const auto& kv : m.asObj()) {
            if (!kv.second.isObj())
                return VoidResult::Err("model \"" + kv.first + "\" must be an object");
            ModelCfg mc;
            mc.alias = kv.first;
            mc.provider = kv.second.at("provider").asStr();
            mc.model = kv.second.at("model").asStr();
            mc.routing = kv.second.at("routing").asStr();
            if (kv.second.has("context")) {
                double n = kv.second.at("context").asNum(-1);
                if (n < 512 || n > 10000000 || n != std::floor(n))
                    return VoidResult::Err("model context must be an integer in 512..10000000");
                mc.context = (long)n;
                mc.contextSet = true;
            }
            if (mc.provider.empty() || mc.model.empty())
                return VoidResult::Err("model \"" + kv.first + "\" needs \"provider\" and \"model\"");
            const ProviderCfg* owner = findProvider(cfg, mc.provider);
            if (!owner)
                return VoidResult::Err("model \"" + kv.first + "\": unknown provider \"" + mc.provider + "\"");
            mc.options = owner->defaults;
            json::Value entry = kv.second;
            // Extra request fields can loosen an account's data policy and a
            // price decides the cost shown: neither is a checkout's to set.
            for (const char* key : {"body", "price"})
                if (isProject && entry.has(key)) {
                    projWarn += "ignoring project config key \"models." + kv.first + "." + key + "\" (user config only)\n";
                    entry.asObj().erase(key);
                }
            if (auto r = parseOptions(entry, "model \"" + kv.first + "\"", mc.options); !r.ok) return r;
            bool replaced = false;
            for (auto& e : cfg.models)
                if (e.alias == mc.alias) {
                    e = mc;
                    replaced = true;
                }
            if (!replaced) cfg.models.push_back(std::move(mc));
        }
    }

    if (v.has("roles")) {
        if (!o.at("roles").isObj()) return typeErr("roles", "an object of role -> model spec");
        for (const auto& [role, spec] : o.at("roles").asObj()) {
            if (role != "main" && role != "fast" && role != "fallback" && role != "review" && role != "subagent")
                return VoidResult::Err("unknown model role: " + role);
            if (!spec.isStr()) return typeErr("roles", "an object of role -> model spec");
            cfg.roles[role] = spec.asStr();
        }
    }
    if (v.has("hooks") && isProject) projWarn += "project config ignored security key: hooks\n";
    if (v.has("hooks") && !isProject) {
        if (!o.at("hooks").isObj()) return typeErr("hooks", "an object of event -> [commands]");
        for (const auto& [ev, cmds] : o.at("hooks").asObj()) {
            if (ev != "post_edit" && ev != "pre_bash" && ev != "post_bash" && ev != "stop" && ev != "goal_done")
                return VoidResult::Err("unknown hook event \"" + ev + "\" (post_edit/pre_bash/post_bash/stop/goal_done)");
            if (!cmds.isArr()) return typeErr("hooks", "an object of event -> [commands]");
            for (const auto& c : cmds.asArr()) {
                if (!c.isStr()) return typeErr("hooks", "an object of event -> [commands]");
                cfg.hooks[ev].push_back(c.asStr());
            }
        }
    }
    for (auto [key, dst] : {std::pair{"review", &cfg.review}, std::pair{"autonomy", &cfg.autonomy},
                           std::pair{"jev", &cfg.jev}}) {
        if (!v.has(key)) continue;
        if (!o.at(key).isBool()) return typeErr(key, "a boolean");
        *dst = o.at(key).asBool();
    }
    if (v.has("working_context_tokens")) {
        long n = integer(o.at("working_context_tokens"));
        if (n != 0 && (n < 4096 || n > 1048576))
            return typeErr("working_context_tokens", "0 (disabled) or 4096..1048576 tokens");
        cfg.workingContextTokens = n;
    }
    // Security authority: user config only. Project config must not escalate.
    auto secKey = [&](const char* k) -> bool {
        if (!v.has(k)) return false;
        if (isProject) {
            projWarn += std::string("ignoring project config key \"") + k +
                        "\" (security authority comes from user config/CLI only)\n";
            return false;
        }
        return true;
    };
    if (secKey("tool_network")) {
        if (!o.at("tool_network").isBool()) return typeErr("tool_network", "a boolean");
        cfg.toolNetwork = o.at("tool_network").asBool();
    }
    if (secKey("bash_timeout")) {
        long t = integer(o.at("bash_timeout"));
        if (t < 1 || t > 3600) return typeErr("bash_timeout", "1..3600 seconds");
        cfg.bashTimeoutSec = (int)t;
    }
    if (secKey("max_rounds")) {
        long m = integer(o.at("max_rounds"));
        if (m < 1 || m > 1000) return typeErr("max_rounds", "1..1000 rounds");
        cfg.maxRounds = (int)m;
    }
    if (secKey("output_limit")) {
        long t = integer(o.at("output_limit"));
        if (t < 1024 || t > 8 * 1024 * 1024)
            return typeErr("output_limit", "1024..8388608 bytes");
        cfg.outputLimitBytes = t;
    }
    for (auto [key, dst] : {std::pair{"disk_budget_gb", &cfg.diskBudgetGb}, std::pair{"disk_reserve_gb", &cfg.diskReserveGb},
                            std::pair{"max_file_gb", &cfg.maxFileGb}}) {
        if (!secKey(key)) continue;
        long g = integer(o.at(key));
        if (g < 0 || g > 65536) return typeErr(key, "0..65536 GiB (0 = off)");
        *dst = (int)g;
    }
    auto strList = [&](const char* k, std::vector<std::string>& dst) -> VoidResult {
        const auto& a = o.at(k);
        if (!a.isArr()) return typeErr(k, "an array of strings");
        for (const auto& e : a.asArr()) {
            if (!e.isStr()) return typeErr(k, "an array of strings");
            dst.push_back(expandHome(e.asStr()));
        }
        return VoidResult::Ok();
    };
    if (secKey("allow_read")) {
        auto r = strList("allow_read", cfg.allowRead);
        if (!r.ok) return r;
    }
    if (secKey("allow_write")) {
        auto r = strList("allow_write", cfg.allowWrite);
        if (!r.ok) return r;
    }
    if (secKey("local_lm")) {
        const auto& l = o.at("local_lm");
        if (!l.isObj()) return typeErr("local_lm", "an object");
        cfg.localLm.server = expandHome(l.at("server").asStr());
        cfg.localLm.model = expandHome(l.at("model").asStr());
        cfg.localLm.keyFile = expandHome(l.at("key_file").asStr());
        cfg.localLm.port = (int)l.at("port").asInt(18735);
        cfg.localLm.threads = (int)l.at("threads").asInt(4);
        cfg.localLm.ctx = (int)l.at("ctx").asInt(4096);
        if (cfg.localLm.port < 1024 || cfg.localLm.port > 65535 || cfg.localLm.threads < 1 ||
            cfg.localLm.threads > 64 || cfg.localLm.ctx < 512)
            return typeErr("local_lm", "valid port (1024..65535), threads (1..64), ctx (>=512)");
    }
    if (secKey("expose_env")) {
        auto r = strList("expose_env", cfg.exposeEnv);
        if (!r.ok) return r;
    }
    if (secKey("mcpServers")) {
        const auto& servers = o.at("mcpServers");
        if (!servers.isObj()) return typeErr("mcpServers", "an object of name -> server");
        for (const auto& [name, entry] : servers.asObj()) {
            if (entry.at("disabled").asBool()) continue;
            auto server = parseMcpServer(name, entry);
            if (!server.ok) return VoidResult::Err(server.error);
            cfg.mcpServers.push_back(std::move(server.value));
        }
    }
    return VoidResult::Ok();
}

}  // namespace

std::vector<std::string> unknownConfigKeys(const json::Value& config) {
    std::vector<std::string> out;
    auto scan = [&](const json::Value& v, std::vector<std::string> known, const std::vector<std::string>& more,
                    const std::string& where) {
        if (!v.isObj()) return;
        known.insert(known.end(), more.begin(), more.end());
        for (const auto& [key, value] : v.asObj()) {
            // "_note", "$schema" and "//" are how people comment JSON.
            if (key.empty() || key[0] == '_' || key[0] == '$' || key[0] == '/' ||
                std::find(known.begin(), known.end(), key) != known.end())
                continue;
            std::string meant = closestName(known, key);
            out.push_back("unknown key \"" + where + key + "\" has no effect" +
                          (meant.empty() ? "" : " (did you mean \"" + meant + "\"?)"));
        }
    };
    scan(config, kTopKeys, {}, "");
    scan(config.at("local_lm"), kLocalLmKeys, {}, "local_lm.");
    for (auto [section, keys] : {std::pair{"providers", &kProviderKeys}, std::pair{"models", &kModelKeys}}) {
        if (!config.at(section).isObj()) continue;
        for (const auto& [name, entry] : config.at(section).asObj()) {
            std::string where = std::string(section) + "." + name + ".";
            scan(entry, *keys, kOptionKeys, where);
            scan(entry.at("price"), kPriceKeys, {}, where + "price.");
        }
    }
    if (config.at("mcpServers").isObj())
        for (const auto& [name, entry] : config.at("mcpServers").asObj()) scan(entry, kMcpKeys, {}, "mcpServers." + name + ".");
    return out;
}

Result<Config> loadConfig(const std::string& workspace) {
    Config cfg = defaultConfig();
    auto overlay = [&](const std::string& path, bool isProject) {
        if (access(path.c_str(), R_OK) != 0) return VoidResult::Ok();
        auto t = readFileBounded(path, 1 << 20);
        if (!t.ok) return VoidResult::Err("cannot read " + path + ": " + t.error);
        auto v = json::parse(t.value);
        if (!v.ok) return VoidResult::Err("invalid JSON in " + path + ": " + v.error);
        std::string warn;
        auto r = parseInto(cfg, v.value, isProject, warn);
        if (!r.ok) return VoidResult::Err(path + ": " + r.error);
        for (const auto& note : unknownConfigKeys(v.value)) warn += note + "\n";
        for (const auto& line : splitLines(warn))
            if (!line.empty()) fprintf(stderr, "pocket: %s: %s\n", path.c_str(), line.c_str());
        return VoidResult::Ok();
    };
    if (auto r = overlay(userConfigPath(), false); !r.ok) return Result<Config>::Err(r.error);
    if (auto r = overlay(projectConfigPath(workspace), true); !r.ok) return Result<Config>::Err(r.error);
    // roles.json (written by /models) wins over config roles.
    if (auto t = readFileBounded(userRolesPath(), 65536); t.ok) {
        auto v = json::parse(t.value);
        if (v.ok)
            for (const auto& [role, spec] : v.value.isObj() ? v.value.asObj() : json::Object{})
                if (spec.isStr()) cfg.roles[role] = spec.asStr();
    }
    if (cfg.roles.count("main") && !cfg.roles["main"].empty()) cfg.defaultModel = cfg.roles["main"];
    return Result<Config>::Ok(std::move(cfg));
}

VoidResult saveRole(const std::string& role, const std::string& spec) {
    if (role != "main" && role != "fast" && role != "fallback" && role != "review" && role != "subagent")
        return VoidResult::Err("unknown model role: " + role);
    auto d = ensureDir(userConfigDir(), 0700);
    if (!d.ok) return d;
    int fd = open((userRolesPath() + ".lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return VoidResult::Err("cannot open model roles lock");
    struct Lease { int fd; ~Lease() { close(fd); } } lease{fd};
    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return VoidResult::Err("invalid model roles lock");
    while (flock(fd, LOCK_EX) != 0) if (errno != EINTR) return VoidResult::Err("cannot lock model roles");
    json::Object roles;
    if (auto t = readFileBounded(userRolesPath(), 65536); t.ok) {
        auto v = json::parse(t.value);
        if (!v.ok || !v.value.isObj()) return VoidResult::Err("invalid roles.json; refusing to overwrite");
        roles = v.value.asObj();
    }
    roles[role] = spec;  // explicit empty clears a role inherited from config.json
    return atomicWriteFile(userRolesPath(), json::stringify(json::Value(roles), true) + "\n", 0600);
}

VoidResult stageChildConfig(const Config& cfg, const std::string& childHome) {
    json::Object providers, models, roles;
    auto options = [](json::Object& o, const ModelOptions& m) {
        o["max_tokens"] = m.maxTokens;
        o["reasoning"] = m.reasoning;
        o["token_parameter"] = m.tokenParameter;
        o["stream_usage"] = m.streamUsage;
        o["prompt_cache"] = m.explicitCache ? json::Value("explicit") : json::Value(m.promptCache);
        if (!m.cacheTtl.empty()) o["cache_ttl"] = m.cacheTtl;
        if (m.body.isObj()) o["body"] = m.body;
        json::Object price;
        for (auto [key, usd] : {std::pair{"input", m.inPrice}, std::pair{"output", m.outPrice},
                                std::pair{"cache_read", m.cacheReadPrice}, std::pair{"cache_write", m.cacheWritePrice}})
            if (usd >= 0) price[key] = usd;
        if (!price.empty()) o["price"] = price;
    };
    auto named = [](const NamedValues& values) {
        json::Object o;
        for (const auto& [name, value] : values) o[name] = value;  // ${ENV_VAR} references, never their values
        return o;
    };
    for (const auto& p : cfg.providers) {
        json::Object o{{"protocol", p.protocol}, {"base_url", p.baseUrl}, {"key_env", p.keyEnv}, {"timeout", p.timeoutSec}};
        if (!p.headers.empty()) o["headers"] = named(p.headers);
        if (!p.query.empty()) o["query"] = named(p.query);
        if (!p.authHeader.empty()) o["auth_header"] = p.authHeader;
        if (!p.sessionKey.empty()) o["session_key"] = p.sessionKey;
        options(o, p.defaults);
        providers[p.name] = std::move(o);
    }
    for (const auto& m : cfg.models) {
        json::Object model{{"provider", m.provider}, {"model", m.model}, {"routing", m.routing}};
        options(model, m.options);
        if (m.contextSet) model["context"] = m.context;
        models[m.alias] = std::move(model);
    }
    auto canonical = [&](std::string spec) {
        std::replace(spec.begin(), spec.end(), ',', '\n');
        std::vector<std::string> resolved;
        for (const auto& one : splitLines(spec)) {
            if (trim(one).empty()) continue;
            auto m = resolveModel(cfg, trim(one));
            if (!m.ok) { resolved.push_back(trim(one)); continue; }
            resolved.push_back(specOf(m.value.provider, m.value.model, m.value.routing));
        }
        return join(resolved, ",");
    };
    for (const char* role : {"main", "fast", "fallback", "review", "subagent"}) {
        auto entry = cfg.roles.find(role);
        roles[role] = entry == cfg.roles.end() ? "" : canonical(entry->second);
    }
    auto sub = cfg.roles.find("subagent");
    std::string model = canonical(sub != cfg.roles.end() && !sub->second.empty() ? sub->second : cfg.defaultModel);
    roles["main"] = model;
    json::Array exposed;
    for (const auto& name : cfg.exposeEnv) exposed.push_back(name);
    json::Value settings = json::Object{{"providers", providers}, {"models", models}, {"roles", roles},
        {"default_model", model}, {"thinking", cfg.thinking}, {"review", cfg.review}, {"autonomy", cfg.autonomy},
        {"jev", cfg.jev}, {"working_context_tokens", cfg.workingContextTokens},
        {"max_rounds", cfg.maxRounds}, {"bash_timeout", cfg.bashTimeoutSec},
        {"tool_network", cfg.toolNetwork}, {"output_limit", cfg.outputLimitBytes}, {"expose_env", exposed},
        {"disk_budget_gb", cfg.diskBudgetGb}, {"disk_reserve_gb", cfg.diskReserveGb}, {"max_file_gb", cfg.maxFileGb}};
    // The fake HOME is tool-writable. Anchor every parent directory so a model
    // cannot redirect the trusted harness into a symlink outside scratch.
    int fd = open(childHome.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return VoidResult::Err("cannot open child HOME directory");
    struct Lease { int fd; ~Lease() { close(fd); } } lease{fd};
    for (const char* part : {".config", "pocketharness"}) {
        if (mkdirat(lease.fd, part, 0700) != 0 && errno != EEXIST)
            return VoidResult::Err("cannot create child config directory");
        int next = openat(lease.fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) return VoidResult::Err("child config directory must not be a symlink");
        close(lease.fd); lease.fd = next;
    }
    std::string path = "/proc/self/fd/" + std::to_string(lease.fd);
    auto writeSettings = [&](const char* name, const json::Value& value) {
        std::string body = json::stringify(value) + "\n", file = path + "/" + name;
        auto old = readFileBounded(file, 1 << 20);
        if (old.ok && old.value == body) return VoidResult::Ok();
        return atomicWriteFile(file, body, 0600);
    };
    auto written = writeSettings("config.json", settings);
    if (!written.ok) return written;
    // Roles override project defaults and replace stale child UI selections.
    return writeSettings("roles.json", roles);
}

bool holdsCredential(const std::string& name, const std::string& value) {
    if (value.empty() || value.find("${") != std::string::npos || value[0] == '/' || value[0] == '~' ||
        value.find_first_not_of("0123456789.") == std::string::npos || value == "true" || value == "false")
        return false;
    std::string n = toLower(name);
    std::replace(n.begin(), n.end(), '-', '_');
    for (const char* word : {"token", "secret", "passw", "credential", "authorization", "private_key", "api_key"})
        if (n.find(word) != std::string::npos) return true;
    for (const char* end : {"key", "auth", "_pass", "_pat", "_pwd", "passphrase", "cookie"})
        if (endsWith(n, end)) return true;
    return false;
}

void Secrets::add(const std::string& setting, const NamedValues& used) {
    for (const auto& [variable, v] : used)
        if (v.size() >= 6 && (holdsCredential(setting, v) || holdsCredential(variable, v) ||
                              (v.size() >= 20 && v.find_first_of("/ ") == std::string::npos) ||
                              (v.find("://") != std::string::npos && v.find('@') != std::string::npos)))
            values.push_back(v);
}

std::string Secrets::hide(std::string text) const {
    for (const auto& secret : values)
        for (size_t at = 0; (at = text.find(secret, at)) != std::string::npos; at += 3) text.replace(at, secret.size(), "***");
    return text;
}

Result<std::string> expandEnvRefs(const std::string& value, NamedValues* used) {
    std::string out;
    size_t from = 0;
    for (size_t at = value.find("${"); at != std::string::npos; at = value.find("${", from)) {
        size_t end = value.find('}', at);
        if (end == std::string::npos) break;
        std::string name = value.substr(at + 2, end - at - 2);
        const char* v = getenv(name.c_str());
        if (!v || !*v) return Result<std::string>::Err("export " + name + " in your shell or " + userEnvPath());
        out.append(value, from, at - from);
        out += trim(v);
        if (used) used->emplace_back(name, trim(v));
        from = end + 1;
    }
    out.append(value, from, std::string::npos);
    return Result<std::string>::Ok(std::move(out));
}

int loadEnvFile(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return 0;
    if (st.st_uid != geteuid() || (st.st_mode & 077)) {
        fprintf(stderr, "pocket: ignoring %s (must be owned by you, mode 0600)\n", path.c_str());
        return 0;
    }
    auto t = readFileBounded(path, 1 << 16);
    if (!t.ok) return 0;
    int n = 0;
    for (std::string line : splitLines(t.value)) {
        line = trim(line);
        if (startsWith(line, "export ")) line = trim(line.substr(7));
        size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), val = trim(line.substr(eq + 1));
        if (val.size() >= 2 && (val[0] == '"' || val[0] == '\'') && val.back() == val[0])
            val = val.substr(1, val.size() - 2);
        if (!validEnvName(k) || val.empty()) continue;
        if (!getenv(k.c_str()) && setenv(k.c_str(), val.c_str(), 0) == 0) ++n;
    }
    return n;
}

Result<ResolvedModel> resolveModel(const Config& cfg, const std::string& spec) {
    std::string s = trim(spec);
    if (s.empty()) s = cfg.defaultModel;
    if (s.empty()) return Result<ResolvedModel>::Err("no model configured");
    // provider:model@routing
    ResolvedModel rm;
    size_t colon = s.find(':');
    if (colon != std::string::npos) {
        std::string pname = s.substr(0, colon);
        std::string rest = s.substr(colon + 1);
        const ProviderCfg* p = findProvider(cfg, pname);
        if (!p)
            return Result<ResolvedModel>::Err("unknown provider \"" + pname +
                                              "\" (see config.json providers)");
        rm.provider = *p;
        // '@' is an upstream pin on OpenRouter only. Elsewhere it is part of
        // the model id: Cloudflare "@cf/meta/...", Vertex "model@20250929".
        size_t at = isOpenRouter(*p) ? rest.rfind('@') : std::string::npos;
        rm.model = rest.substr(0, at);
        if (at != std::string::npos) rm.routing = rest.substr(at + 1);
        if (rm.model.empty()) return Result<ResolvedModel>::Err("empty model id in \"" + s + "\"");
        rm.spec = s;
        rm.context = 200000;  // last resort; dynamic /models lookup refines this
        if (isLoopbackHttp(p->baseUrl)) rm.context = 32768;  // conservative local fallback
        rm.options = p->defaults;
        // Inherit context size from a matching alias with explicit context.
        for (const auto& m : cfg.models)
            if (m.provider == pname && m.model == rm.model) {
                if (m.contextSet) rm.context = m.context;
                rm.options = m.options;
                break;
            }
        return Result<ResolvedModel>::Ok(std::move(rm));
    }
    // alias lookup
    for (const auto& m : cfg.models)
        if (m.alias == s) {
            const ProviderCfg* p = findProvider(cfg, m.provider);
            if (!p) return Result<ResolvedModel>::Err("alias \"" + s + "\": unknown provider");
            rm.provider = *p;
            rm.model = m.model;
            rm.routing = m.routing;
            rm.context = m.context;
            if (!m.contextSet && isLoopbackHttp(p->baseUrl)) rm.context = 32768;
            rm.options = m.options;
            rm.spec = specOf(*p, m.model, m.routing);
            return Result<ResolvedModel>::Ok(std::move(rm));
        }
    return Result<ResolvedModel>::Err("unknown model \"" + s +
                                      "\" (use provider:model, or a models{} alias)");
}

bool hasExplicitContext(const Config& cfg, const std::string& provider,
                        const std::string& model) {
    for (const auto& m : cfg.models)
        if (m.contextSet && m.provider == provider && m.model == model) return true;
    return false;
}

}  // namespace pocket
