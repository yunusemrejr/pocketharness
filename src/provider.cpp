// PocketHarness - provider implementation, part 1: bodies + stream parsing.
#include "provider.h"

#include <cstring>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <time.h>

#include <cstdio>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>

#include "brain.h"
#include "catalog.h"
#include "process.h"
#include "sandbox.h"

namespace pocket {

std::string modelKey(const ResolvedModel& m) { return m.provider.name + ":" + m.model; }

namespace {

json::Value toolCallToOpenAi(const ToolCall& tc) {
    json::Object fn;
    fn["name"] = json::Value(tc.name);
    fn["arguments"] = json::Value(tc.argsJson.empty() ? "{}" : tc.argsJson);
    json::Object o;
    o["id"] = json::Value(tc.id);
    o["type"] = json::Value("function");
    o["function"] = json::Value(std::move(fn));
    return json::Value(std::move(o));
}

// DeepSeek's own API (thinking toggle, mandatory reasoning replay).
bool isDeepSeek(const ResolvedModel& m) {
    return m.provider.name == "deepseek" || urlHostIs(m.provider.baseUrl, "api.deepseek.com");
}

// Google's own API signs the thoughts behind a tool call and rejects the
// history when a signature does not come back.
bool signsToolCalls(const ResolvedModel& m) {
    return urlHostIs(m.provider.baseUrl, "googleapis.com") && toLower(m.model).find("gemini") != std::string::npos;
}

// OpenRouter's names for OpenAI models. "~openai/gpt-sol-latest" stands for
// the newest of its series.
bool fromOpenAi(const std::string& model) {
    const std::string id = toLower(model);
    return startsWith(id, "openai/") || startsWith(id, "~openai/");
}

// The reply budget, within what the model can produce at all.
long outputBudget(const ChatRequest& req) {
    const long most = req.model.options.maxOutput;
    return most > 0 ? std::min(req.maxTokens, most) : req.maxTokens;
}

// Endpoints that cache only what a cache_control block marks. Claude works
// that way everywhere, and OpenRouter documents it for Alibaba's Qwen too.
// Everyone else caches prefixes unasked, and a strict server may reject the
// field, so it goes nowhere else unless the config says so.
bool wantsCacheMarks(const ChatRequest& req) {
    const ModelOptions& o = req.model.options;
    if (!o.promptCache || !req.reusePrefix) return false;
    if (o.explicitCache || req.model.provider.protocol == "anthropic") return true;
    std::string id = toLower(req.model.model);
    return isOpenRouter(req.model.provider) &&
           (id.find("anthropic/") != std::string::npos || startsWith(id, "qwen/"));
}

bool isThinking(const json::Value& block) {
    const std::string& type = block.at("type").asStr();
    return type == "thinking" || type == "redacted_thinking";
}

json::Object textBlock(const std::string& text) {
    json::Object o;
    o["type"] = "text";
    o["text"] = text;
    return o;
}

json::Value cacheMark(const ModelOptions& o) {
    json::Object mark{{"type", "ephemeral"}};
    if (!o.cacheTtl.empty()) mark["ttl"] = o.cacheTtl;
    return mark;
}

// Mark the end of the first `count` messages. Content must not change shape
// when the marker moves on, so callers build blocks for every message. Empty
// text cannot carry a marker, and neither can a thinking block.
void markEnd(json::Array& messages, size_t count, const json::Value& mark) {
    while (count-- > 0) {
        auto& message = messages[count].asObj();
        auto content = message.find("content");
        if (content == message.end() || !content->second.isArr()) continue;
        auto& blocks = content->second.asArr();
        for (auto b = blocks.rbegin(); b != blocks.rend(); ++b) {
            const std::string& type = b->at("type").asStr();
            if (isThinking(*b) || type == "fallback" || type == "image_url" ||
                (type == "text" && b->at("text").asStr().empty()))
                continue;
            b->asObj()["cache_control"] = mark;
            return;
        }
    }
}

// The next request finds the conversation up to a marker and pays only for what
// was added since. Where the last request ended, before the reply to it, is
// marked again: some hosts search just 20 blocks back, and ten calls with
// their results are as many.
void markConversation(json::Array& messages, const json::Value& mark) {
    size_t reply = messages.size();
    while (reply > 0 && messages[reply - 1].at("role").asStr() != "assistant") --reply;
    if (reply > 0) markEnd(messages, reply - 1, mark);
    markEnd(messages, messages.size(), mark);
}

// The level to send when an endpoint only takes some of them: the highest one
// it accepts that is no higher than asked, else its lowest. "" = say nothing:
// whoever asked for thinking does not want it switched off.
std::string wireEffort(const ModelOptions& o, const std::string& level) {
    const auto& all = kEffortLevels;
    const std::string accepted = "," + o.efforts + ",";
    auto takes = [&](const std::string& l) { return (l != "none" || level == "none") && accepted.find("," + l + ",") != std::string::npos; };
    auto asked = std::find(all.begin(), all.end(), level);
    if (o.efforts.empty() || asked == all.end()) return level;
    for (auto l = asked + 1; l != all.begin();) if (takes(*--l)) return *l;
    for (auto l = asked; l != all.end(); ++l) if (takes(*l)) return *l;
    return "";
}

// The object that carries it, or nothing at all.
void setEffort(json::Object& body, const char* field, const ModelOptions& o, const std::string& level) {
    const std::string l = wireEffort(o, level);
    if (l.empty()) return;
    if (!body[field].isObj()) body[field] = json::obj();
    body[field].asObj()["effort"] = l;
}

// What every body gets last: the session's pin, and the extra fields from the
// user's config, which win over everything pocket chose.
json::Value finishBody(json::Object body, const ChatRequest& req) {
    const ModelOptions& o = req.model.options;
    // One stable id per Pocket session keeps follow-ups on the machine that
    // holds the warm cache. A header pin is added with the other headers.
    const std::string pin = o.promptCache ? sessionKeyOf(req.model.provider) : "";
    if (!pin.empty() && !startsWith(pin, "header:") && !req.sessionTag.empty()) body[pin] = req.sessionTag;
    json::Value v(std::move(body));
    if (o.body.isObj()) json::mergePatch(v, o.body);
    return v;
}

json::Value toolSchema(const ToolDef& t) {
    auto schema = json::parse(t.paramsJson);
    return schema.ok ? std::move(schema.value) : json::Value(json::obj());
}

// Shared usage-block reader (streaming deltas and full responses alike).
// Reads exactly what the provider reported; absent fields stay -1.
void readUsage(const json::Value& u, Usage& r) {
    if (!u.isObj()) return;
    auto count = [](const json::Value& v, long fallback) {
        double n = v.asNum(-1);
        return n >= 0 && n <= 1000000000 && n == std::floor(n) ? (long)n : fallback;
    };
    auto take = [&](const json::Value& from, const char* key, long& dst) {
        if (from.has(key)) dst = count(from.at(key), dst);
    };
    take(u, "prompt_tokens", r.inTokens);
    take(u, "completion_tokens", r.outTokens);
    take(u, "cached_tokens", r.cacheHit);  // Moonshot
    take(u, "prompt_cache_hit_tokens", r.cacheHit);  // DeepSeek
    take(u, "prompt_cache_miss_tokens", r.cacheMiss);
    for (const char* details : {"prompt_tokens_details", "input_tokens_details"}) {
        take(u.at(details), "cached_tokens", r.cacheHit);
        take(u.at(details), "cache_write_tokens", r.cacheWrite);
    }
    if (u.has("input_tokens")) {  // Anthropic counts the cached parts separately
        long fresh = count(u.at("input_tokens"), -1);
        long created = count(u.at("cache_creation_input_tokens"), u.has("cache_creation_input_tokens") ? -1 : 0);
        long cached = count(u.at("cache_read_input_tokens"), u.has("cache_read_input_tokens") ? -1 : 0);
        if (fresh >= 0 && created >= 0 && cached >= 0) r.inTokens = fresh + created + cached;
        if (u.has("cache_read_input_tokens")) r.cacheHit = cached;
        if (u.has("cache_creation_input_tokens")) r.cacheWrite = created;
    }
    take(u, "output_tokens", r.outTokens);
    if (r.cacheHit >= 0 && r.inTokens >= r.cacheHit && !u.has("prompt_cache_miss_tokens"))
        r.cacheMiss = r.inTokens - r.cacheHit;
    if (u.has("cost") && u.at("cost").isNum()) {
        double reported = u.at("cost").asNum(-1);
        if (std::isfinite(reported) && reported >= 0) r.cost = reported;
    }
}

long streamIndex(const json::Value& v, long fallback = 0) {
    if (v.isNull()) return fallback;
    double n = v.asNum(-1);
    return n >= 0 && n < 64 && n == std::floor(n) ? (long)n : -1;
}

// Append to a string member in place: rebuilding it for every delta makes a
// long thinking block cost quadratic time.
void appendTo(json::Object& o, const char* key, const std::string& more) {
    auto& v = o[key];
    if (!v.isStr()) v = std::string();
    std::get<std::string>(v.data) += more;
}

// Message content is a string, or a list of typed parts (Mistral sends its
// thinking as one of them).
void readContent(const json::Value& c, std::string& text, std::string& reasoning) {
    if (c.isStr()) { text += c.asStr(); return; }
    for (const auto& part : c.asArr()) {
        if (part.at("type").asStr() == "thinking") readContent(part.at("thinking"), reasoning, reasoning);
        else text += part.at("text").asStr();
    }
}

// The thoughts to send back, in the order they came. Text and summaries come in
// pieces, which belong together until a signature closes them. Everything else
// comes whole: of two encrypted ones glued together, neither can be read. The
// "index" is optional and adds nothing.
void addThought(json::Array& thoughts, const json::Value& piece) {
    if (!piece.isObj()) return;
    const std::string& type = piece.at("type").asStr();
    const bool whole = !type.empty() && type != "reasoning.text" && type != "reasoning.summary";
    if (thoughts.empty() || whole || (!type.empty() && type != thoughts.back().at("type").asStr()) ||
        (!thoughts.back().at("signature").asStr().empty() && !piece.at("text").asStr().empty())) {
        thoughts.push_back(piece);
        return;
    }
    auto& open = thoughts.back().asObj();
    for (const auto& [key, value] : piece.asObj()) {
        if ((key == "text" || key == "summary") && value.isStr()) appendTo(open, key.c_str(), value.asStr());
        else if (auto& have = open[key]; have.isNull() || (have.isStr() && have.asStr().empty())) have = value;
    }
}

// Claude and Gemini check signatures, so text without one cannot go back to
// them. OpenRouter's own SDK leaves it out as well.
void keepThoughts(json::Object& replay, json::Array thoughts) {
    thoughts.erase(std::remove_if(thoughts.begin(), thoughts.end(), [](const json::Value& t) {
        const std::string& format = t.at("format").asStr();
        return t.at("type").asStr() == "reasoning.text" && t.at("signature").asStr().empty() &&
               (startsWith(format, "anthropic-claude") || startsWith(format, "google-gemini"));
    }), thoughts.end());
    if (!thoughts.empty()) replay["reasoning_details"] = std::move(thoughts);
}

// Why a request was declined: {"category": "cyber", "explanation": "..."}.
std::string refusalDetail(const json::Value& details) {
    std::string category = details.at("category").asStr(), why = details.at("explanation").asStr();
    return category + (category.empty() || why.empty() ? "" : ": ") + why;
}

std::vector<std::string> providerEnv(const std::string& stage) {
    std::vector<std::string> env = {"PATH=/usr/bin:/bin", "HOME=" + stage};
    for (const char* name : {"HTTPS_PROXY", "https_proxy", "HTTP_PROXY", "http_proxy",
                             "ALL_PROXY", "all_proxy", "NO_PROXY", "no_proxy",
                             "SSL_CERT_FILE", "SSL_CERT_DIR", "CURL_CA_BUNDLE"})
        if (const char* v = getenv(name)) env.push_back(std::string(name) + "=" + v);
    return env;
}

// Where those certificates are. Behind a company proxy that is often the home
// folder, which curl's sandbox hides. The folder variable can name several.
std::vector<std::string> certificatePaths() {
    std::vector<std::string> paths;
    for (const char* name : {"SSL_CERT_FILE", "CURL_CA_BUNDLE"})
        if (const char* v = getenv(name)) paths.push_back(v);
    std::istringstream folders(getenv("SSL_CERT_DIR") ? getenv("SSL_CERT_DIR") : "");
    for (std::string folder; std::getline(folders, folder, ':');) paths.push_back(folder);
    return paths;
}

}  // namespace

double listCost(const ModelOptions& p, const Usage& u) {
    if (p.inPrice < 0 || p.outPrice < 0 || u.inTokens < 0) return -1;
    const long hit = std::clamp(u.cacheHit, 0L, u.inTokens);
    const long written = std::clamp(u.cacheWrite, 0L, u.inTokens - hit);
    const double read = p.cacheReadPrice >= 0 ? p.cacheReadPrice : p.inPrice / 4;
    const double write = p.cacheWritePrice >= 0 ? p.cacheWritePrice : p.inPrice * (p.cacheTtl.empty() ? 1.25 : 2);
    return ((double)(u.inTokens - hit - written) * p.inPrice + (double)hit * read + (double)written * write +
            (double)std::max(0L, u.outTokens) * p.outPrice) / 1e6;
}

ClaudeTraits claudeTraits(const std::string& modelId) {
    ClaudeTraits t;
    std::string id = toLower(modelId);
    size_t at = id.find("claude");
    if (at == std::string::npos) return t;
    t.claude = true;
    // claude-opus-4-7, claude-3-5-sonnet-20241022, anthropic/claude-opus-4.7,
    // us.anthropic.claude-opus-4-7-v1:0, claude-haiku-4-5@20251001: the version
    // is the first number and the one right after it. Longer numbers are dates.
    std::string family;
    long version[2] = {-1, 0};
    int have = 0;
    bool open = true;  // the minor version must follow the major directly
    for (size_t i = at; i < id.size();) {
        size_t end = i;
        while (end < id.size() && isalnum((unsigned char)id[end])) ++end;
        std::string word = id.substr(i, end - i);
        bool number = !word.empty() && word.size() <= 2 && word.find_first_not_of("0123456789") == std::string::npos;
        if (number && open && have < 2) version[have++] = std::stol(word);
        else if (have) open = false;
        for (const char* known : {"opus", "sonnet", "haiku", "fable", "mythos"})
            if (word == known) family = known;
        i = end + 1;
    }
    long v = have ? version[0] * 100 + version[1] : 9999;
    const bool fable = family == "fable" || family == "mythos";
    t.effort = v >= 406;
    t.xhigh = v >= 407;
    t.thinksUnasked = v >= 500;
    t.canDisable = (family == "opus" && v == 500) || (family == "sonnet" && v == 500) || (family == "haiku" && v == 505);
    t.bindsReplay = v >= (fable ? 501 : 505);
    if (t.bindsReplay && family != "haiku") t.cachedShare = fable ? 0.025 : 0.05;
    return t;
}

bool effortKeysCache(const ResolvedModel& m) {
    // Documented: Claude keys its message cache on thinking and effort, OpenAI
    // renders the effort into the prompt, and so does the open gpt-oss format.
    if (claudeTraits(m.model).claude || m.provider.protocol == "codex" || isOpenAi(m.provider)) return true;
    if (fromOpenAi(m.model) || toLower(m.model).find("gpt-oss") != std::string::npos) return true;
    for (const auto& q : brainQuirks(modelKey(m)))
        if (q == "effort_keys_cache") return true;
    return false;
}

json::Value buildOpenAiBody(const ChatRequest& req, bool withSystem) {
    const ModelOptions& opt = req.model.options;
    const bool openRouter = isOpenRouter(req.model.provider), deepSeek = isDeepSeek(req.model);
    const bool marks = wantsCacheMarks(req), signed_ = signsToolCalls(req.model);
    const std::string self = modelKey(req.model);
    auto content = [&](const std::string& text) {
        if (!marks) return json::Value(text);
        json::Array blocks;
        blocks.push_back(textBlock(text));
        return json::Value(std::move(blocks));
    };
    json::Object b;
    b["model"] = json::Value(req.model.model);
    json::Array msgs;
    msgs.reserve(req.messages.size() + 1);
    if (withSystem && !req.system.empty()) {
        json::Object o;
        o["role"] = "system";
        o["content"] = content(req.system);
        if (marks) o["content"].asArr()[0].asObj()["cache_control"] = cacheMark(opt);
        msgs.push_back(std::move(o));
    }
    for (const auto& m : req.messages) {
        json::Object o;
        o["role"] = json::Value(m.role);
        if (m.role == "tool") o["tool_call_id"] = json::Value(m.toolCallId);
        if (m.role == "assistant") {
            o["content"] = json::Value(m.content);
            const bool own = !req.dropReplay && m.replay.at("model").asStr() == self;
            if (!m.toolCalls.empty()) {
                json::Array tcs;
                for (const auto& tc : m.toolCalls) {
                    tcs.push_back(toolCallToOpenAi(tc));
                    const auto& extra = m.replay.at("tool_extra").at(tc.id);
                    if (own && !extra.isNull()) tcs.back().asObj()["extra_content"] = extra;
                }
                // Calls another model made have no signature; this value, which
                // Google's own CLI sends, says so.
                if (signed_ && !tcs[0].has("extra_content"))
                    tcs[0].asObj()["extra_content"] = json::Object{{"google", json::Object{
                        {"thought_signature", "skip_thought_signature_validator"}}}};
                o["tool_calls"] = json::Value(std::move(tcs));
            }
            if (own)
                for (const char* key : {"reasoning_content", "reasoning_details"})
                    if (m.replay.has(key)) o[key] = m.replay.at(key);
            // DeepSeek thinking mode rejects any assistant turn replayed without
            // reasoning_content (fallback-model or thinking-off turns); empty is accepted.
            if (deepSeek && !o.count("reasoning_content")) o["reasoning_content"] = json::Value("");
        } else if (m.role == "user" && !m.images.empty()) {
            json::Array parts;
            parts.push_back(textBlock(m.content));
            for (const auto& img : m.images) {
                std::string url;
                url.reserve(img.mime.size() + img.b64.size() + 16);
                url.append("data:").append(img.mime).append(";base64,").append(img.b64);
                json::Object u, p;
                u["url"] = json::Value(std::move(url));
                p["type"] = "image_url";
                p["image_url"] = json::Value(std::move(u));
                parts.push_back(std::move(p));
            }
            o["content"] = json::Value(std::move(parts));
        } else {
            o["content"] = content(m.content);
        }
        msgs.push_back(std::move(o));
    }
    if (marks) markConversation(msgs, cacheMark(opt));
    b["messages"] = json::Value(std::move(msgs));
    if (!req.tools.empty()) {
        json::Array tools;
        for (const auto& t : req.tools) {
            json::Object fn, o;
            fn["name"] = json::Value(t.name);
            fn["description"] = json::Value(t.description);
            fn["parameters"] = toolSchema(t);
            o["type"] = "function";
            o["function"] = json::Value(std::move(fn));
            tools.push_back(std::move(o));
        }
        b["tools"] = json::Value(std::move(tools));
    }
    b["stream"] = json::Value(req.stream);
    if (req.stream && opt.streamUsage) b["stream_options"] = json::Object{{"include_usage", true}};
    b[opt.tokenParameter] = json::Value(outputBudget(req));
    // Reasoning knob only when explicitly requested (compat with strict
    // servers). Where silence means "think at the default effort", "off" has
    // to be said: OpenRouter turns reasoning off or takes a mandatory
    // reasoner's lowest effort, OpenAI has the level "none".
    const bool off = req.thinking == "off" || req.thinking == "none";
    if (opt.reasoning == "none" || req.thinking == "auto") {
    } else if (openRouter) {
        if (off && !opt.thinkOff.empty())
            b["reasoning"] = opt.thinkOff == "disable" ? json::Object{{"enabled", false}} : json::Object{{"effort", opt.thinkOff}};
        else if (req.thinking != "off") setEffort(b, "reasoning", opt, req.thinking);
    } else if (req.thinking != "off" || isOpenAi(req.model.provider)) {
        if (std::string level = wireEffort(opt, off ? "none" : req.thinking); !level.empty()) b["reasoning_effort"] = level;
    }
    // DeepSeek thinks by default, so "none" must be sent as an explicit disable.
    const bool silent = off || opt.reasoning == "none";
    if (deepSeek && (silent || req.thinking != "auto"))
        b["thinking"] = json::Object{{"type", silent ? "disabled" : "enabled"}};
    // OpenRouter provider routing, e.g. model "hy4-preview@deepinfra".
    if (!req.model.routing.empty() && req.model.routing != "auto" && openRouter)
        b["provider"] = json::Object{{"order", json::Array{req.model.routing}}, {"allow_fallbacks", false}};
    // OpenAI's models since GPT-5.6 store every prompt unasked and charge a
    // quarter extra for it. Nothing is stored without marks in this mode.
    if (openRouter && fromOpenAi(req.model.model) && opt.promptCache && opt.cacheOptOut && !req.reusePrefix &&
        opt.cacheWritePrice > opt.inPrice)
        b["prompt_cache_options"] = json::Object{{"mode", "explicit"}};
    return finishBody(std::move(b), req);
}

std::string repairToolArgs(const std::string& raw, std::string* why) {
    auto isObj = [](const std::string& s) { auto p = json::parse(s); return p.ok && p.value.isObj(); };
    std::string s = trim(raw);
    if (s.empty()) return "{}";
    if (isObj(s)) return s;
    auto first = json::parse(s);
    if (first.ok && first.value.isStr() && isObj(first.value.asStr())) return first.value.asStr();
    size_t start = s.find('{');
    if (start == std::string::npos) {
        if (why) *why = first.ok ? "not a JSON object" : first.error;
        return "";
    }
    std::string out;
    int depth = 0;
    bool inStr = false, esc = false;
    size_t i = start;
    for (; i < s.size(); ++i) {
        unsigned char c = (unsigned char)s[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
            else if (c < 0x20) {  // raw newline/tab inside a string
                static const char* hex = "0123456789abcdef";
                out += c == '\n' ? "\\n" : c == '\t' ? "\\t" : c == '\r' ? "\\r"
                       : std::string("\\u00") + hex[c >> 4] + hex[c & 15];
                continue;
            }
        } else if (c == '"') inStr = true;
        else if (c == '{' || c == '[') ++depth;
        else if ((c == '}' || c == ']') && --depth == 0) { out += (char)c; ++i; break; }
        out += (char)c;
    }
    // A cut-off object is never closed by guesswork: a half-written file must
    // not land on disk. Trailing junk is dropped only when it is not another call.
    std::string rest = s.substr(i);
    if (depth != 0 || inStr) { if (why) *why = "arguments were cut off"; return ""; }
    if (rest.find('{') != std::string::npos) { if (why) *why = "several JSON objects glued together"; return ""; }
    if (isObj(out)) return out;
    if (why) *why = first.error.empty() ? "not a JSON object" : first.error;
    return "";
}

json::Value buildAnthropicBody(const ChatRequest& req) {
    const ModelOptions& opt = req.model.options;
    const bool marks = wantsCacheMarks(req);
    const std::string self = modelKey(req.model);
    json::Object b;
    b["model"] = json::Value(req.model.model);
    const long maxTokens = outputBudget(req);
    b["max_tokens"] = json::Value((double)maxTokens);
    if (!req.system.empty()) {
        // Tools render before the system prompt, so this marker covers both. It
        // stays a hit when the conversation is compacted or a new one starts.
        if (marks) {
            json::Object block = textBlock(req.system);
            block["cache_control"] = cacheMark(opt);
            json::Array blocks;
            blocks.push_back(std::move(block));
            b["system"] = json::Value(std::move(blocks));
        } else b["system"] = json::Value(req.system);
    }
    json::Array msgs;
    msgs.reserve(req.messages.size());
    for (const auto& m : req.messages) {
        json::Array blocks;
        if (m.role == "tool") {
            json::Object tr;
            tr["type"] = "tool_result";
            tr["tool_use_id"] = json::Value(m.toolCallId);
            tr["content"] = json::Value(m.content);
            // All results from one tool batch belong in the immediately following
            // user message, not a series of separate user messages.
            if (!msgs.empty() && msgs.back().at("role").asStr() == "user" &&
                msgs.back().at("content").at(0).at("type").asStr() == "tool_result") {
                msgs.back().asObj()["content"].asArr().push_back(std::move(tr));
                continue;
            }
            blocks.push_back(std::move(tr));
        } else if (m.role == "assistant") {
            if (!req.dropReplay && m.replay.at("model").asStr() == self)
                for (const auto& block : m.replay.at("thinking").asArr()) blocks.push_back(block);
            if (!m.content.empty()) blocks.push_back(textBlock(m.content));
            for (const auto& tc : m.toolCalls) {
                json::Object tu;
                tu["type"] = "tool_use";
                tu["id"] = json::Value(tc.id);
                tu["name"] = json::Value(tc.name);
                auto args = json::parse(tc.argsJson.empty() ? "{}" : tc.argsJson);
                tu["input"] = args.ok ? std::move(args.value) : json::Value(json::obj());
                blocks.push_back(std::move(tu));
            }
        } else {
            if (!m.content.empty() || m.images.empty()) blocks.push_back(textBlock(m.content));
            for (const auto& img : m.images) {
                json::Object src, image;
                src["type"] = "base64";
                src["media_type"] = json::Value(img.mime);
                src["data"] = json::Value(img.b64);
                image["type"] = "image";
                image["source"] = json::Value(std::move(src));
                blocks.push_back(std::move(image));
            }
        }
        json::Object o;
        o["role"] = m.role == "assistant" ? "assistant" : "user";
        o["content"] = json::Value(std::move(blocks));
        msgs.push_back(std::move(o));
    }
    if (marks) markConversation(msgs, cacheMark(opt));
    b["messages"] = json::Value(std::move(msgs));
    if (!req.tools.empty()) {
        json::Array tools;
        for (const auto& t : req.tools) {
            json::Object o;
            o["name"] = json::Value(t.name);
            o["description"] = json::Value(t.description);
            o["input_schema"] = toolSchema(t);
            tools.push_back(std::move(o));
        }
        b["tools"] = json::Value(std::move(tools));
    }
    b["stream"] = json::Value(req.stream);
    const ClaudeTraits claude = claudeTraits(req.model.model);
    const bool off = req.thinking == "off" || req.thinking == "none";
    if (opt.reasoning == "none" || req.thinking == "auto") {
        // Nothing asked for: the endpoint's own default applies.
    } else if (off) {
        // Silence means "think at the default effort" to newer Claude models.
        if (claude.thinksUnasked && claude.canDisable) b["thinking"] = json::Object{{"type", "disabled"}};
        else if (claude.thinksUnasked) setEffort(b, "output_config", opt, "low");
    } else if (opt.reasoning == "adaptive" || (opt.reasoning != "budget" && claude.effort)) {
        json::Object thinking{{"type", "adaptive"}};
        if (claude.xhigh && opt.thinkingDisplay) thinking["display"] = "summarized";  // these stream empty thinking by default
        b["thinking"] = json::Value(std::move(thinking));
        std::string effort = req.thinking == "minimal" ? "low" : req.thinking;
        if (effort == "xhigh" && !claude.xhigh) effort = "high";
        setEffort(b, "output_config", opt, effort);
    } else if (maxTokens > 1024) {
        long budget = req.thinking == "minimal" ? 1024 : req.thinking == "low" ? 2048 :
                      req.thinking == "medium" ? 8000 : req.thinking == "high" ? 16000 : 32000;
        budget = std::min(budget, std::max(1024L, maxTokens * 3 / 4));
        b["thinking"] = json::Object{{"type", "enabled"}, {"budget_tokens", budget}};
    }
    return finishBody(std::move(b), req);
}

json::Value buildCodexBody(const ChatRequest& req) {
    const std::string self = modelKey(req.model);
    auto item = [](const char* type, const char* role, json::Array content) {
        json::Object o;
        o["type"] = type;
        o["role"] = role;
        o["content"] = json::Value(std::move(content));
        return o;
    };
    auto text = [](const char* type, const std::string& value) {
        json::Object o;
        o["type"] = type;
        o["text"] = json::Value(value);
        json::Array parts;
        parts.push_back(std::move(o));
        return parts;
    };
    json::Array input;
    for (const auto& m : req.messages) {
        if (m.role == "tool") {
            json::Object o;
            o["type"] = "function_call_output";
            o["call_id"] = json::Value(m.toolCallId);
            o["output"] = json::Value(m.content);
            input.push_back(std::move(o));
        } else if (m.role == "assistant") {
            if (!req.dropReplay && m.replay.at("model").asStr() == self)
                for (const auto& stored : m.replay.at("items").asArr()) input.push_back(stored);
            if (!m.content.empty()) input.push_back(item("message", "assistant", text("output_text", m.content)));
            for (const auto& tc : m.toolCalls)
                input.push_back(json::Object{{"type", "function_call"}, {"call_id", tc.id}, {"name", tc.name},
                                             {"arguments", tc.argsJson.empty() ? "{}" : tc.argsJson}});
        } else {
            json::Array parts = text("input_text", m.content);
            for (const auto& img : m.images) {
                json::Object o;
                o["type"] = "input_image";
                o["image_url"] = json::Value("data:" + img.mime + ";base64," + img.b64);
                parts.push_back(std::move(o));
            }
            input.push_back(item("message", "user", std::move(parts)));
        }
    }
    json::Array tools;
    for (const auto& t : req.tools)
        tools.push_back(json::Object{{"type", "function"}, {"name", t.name}, {"description", t.description},
                                     {"parameters", toolSchema(t)}});
    json::Object b{{"model", req.model.model}, {"instructions", req.system.empty() ? "You are a helpful assistant." : req.system},
                   {"tool_choice", "auto"}, {"parallel_tool_calls", true},
                   {"stream", true}, {"store", false}, {"include", json::Array{"reasoning.encrypted_content"}},
                   {"text", json::Object{{"verbosity", "low"}}}};
    b["input"] = json::Value(std::move(input));
    b["tools"] = json::Value(std::move(tools));
    if (!req.sessionTag.empty()) b["prompt_cache_key"] = req.sessionTag;
    if (req.model.options.reasoning != "none" && req.thinking != "auto" && req.thinking != "off") {
        b["reasoning"] = json::Object{{"summary", "auto"}};
        setEffort(b, "reasoning", req.model.options, req.thinking == "max" ? "xhigh" : req.thinking);
    }
    return finishBody(std::move(b), req);
}

// ---------------------------------------------------------------------------
// Errors, in the provider's words.
// ---------------------------------------------------------------------------
std::string wireError(const json::Value& v) {
    if (v.isArr()) return wireError(v.at((size_t)0));  // Gemini wraps its error object in a list
    const auto& e = v.at("error");
    if (e.isNull() || (e.isBool() && !e.asBool()) || (e.isObj() && e.size() == 0)) return "";
    std::string msg = e.isStr() ? e.asStr() : e.at("message").asStr();
    // A gateway's own text is often just "Provider returned error"; what the
    // upstream said, which is the actionable part, sits in the metadata.
    const auto& meta = e.at("metadata");
    std::string raw = trim(meta.at("raw").asStr());
    if (auto inner = json::parseWire(raw); inner.ok)
        if (std::string text = wireError(inner.value); !text.empty()) raw = text;
    if (!raw.empty() && msg.find(raw) == std::string::npos) {
        std::string who = meta.at("provider_name").asStr();
        msg += (msg.empty() ? "" : " ") + ("(" + (who.empty() ? "upstream" : who) + ": " + raw.substr(0, 400) + ")");
    }
    if (msg.empty()) return json::stringify(e).substr(0, 400);
    // "Invalid value: 'max'" does not say of what; the field does.
    const std::string& param = e.at("param").asStr();
    return param.empty() || msg.find(param) != std::string::npos ? msg : msg + " (" + param + ")";
}

bool isContextOverflow(const std::string& err) {
    std::string e = toLower(err);
    if (startsWith(e, "http ")) {
        // 413 is the size of the request itself. Other statuses (429 above
        // all, which also speaks of "too many tokens") are different problems.
        if (startsWith(e, "http 413")) return true;
        if (!startsWith(e, "http 400") && !startsWith(e, "http 422") && !startsWith(e, "http 500")) return false;
    }
    for (const char* k : {"context length", "context window", "context_length", "context_window", "context size",
                          "context limit", "prompt is too long", "prompt too long", "prompt length", "input is too long",
                          "input token count", "exceeded model token limit", "exceeds max length", "reduce the length"})
        if (e.find(k) != std::string::npos) return true;
    return false;
}

long contextLimitFromError(const std::string& err) {
    std::string e = toLower(err);
    e.erase(std::remove(e.begin(), e.end(), ','), e.end());  // "131,072 tokens"
    auto plausible = [](const std::string& digits) {
        long n = digits.empty() || digits.size() > 8 ? -1 : std::stol(digits);
        return n >= 1024 && n <= 10000000 ? n : -1L;
    };
    auto digitsAt = [&](size_t at) {
        size_t end = at;
        while (end < e.size() && isdigit((unsigned char)e[end])) ++end;
        return e.substr(at, end - at);
    };
    // "prompt is too long: 208310 tokens > 200000 maximum", "... 190000 + 21333
    // > 200000", "maximum context length is 131072 tokens", and relatives.
    for (const char* before : {"context length is ", "context length of ", "prompt length is ", "context window of ",
                               "context size (", "tokens allowed (", "model token limit: ", "> "}) {
        size_t at = e.find(before);
        if (at == std::string::npos) continue;
        if (long n = plausible(digitsAt(at + strlen(before))); n > 0) return n;
    }
    // "... too large for model with 32768 maximum context length"
    if (size_t at = e.find(" maximum context length"); at != std::string::npos && at > 0) {
        size_t start = at;
        while (start > 0 && isdigit((unsigned char)e[start - 1])) --start;
        return plausible(e.substr(start, at - start));
    }
    return -1;
}

void CodexStreamAcc::feed(const json::Value& p) {
    std::string type = p.at("type").asStr();
    if (type == "response.output_text.delta") text += p.at("delta").asStr();
    else if (type == "response.reasoning_summary_text.delta") reasoning += p.at("delta").asStr();
    else if (type == "response.output_item.done") {
        const auto& item = p.at("item");
        std::string it = item.at("type").asStr();
        if (it == "function_call")
            calls.push_back({item.at("call_id").asStr(), item.at("name").asStr(), item.at("arguments").asStr(), ""});
        else if (it == "reasoning") items.push_back(item);
    } else if (type == "response.completed" || type == "response.incomplete") {
        done = type == "response.completed";
        const auto& r = p.at("response");
        if (model.empty()) model = r.at("model").asStr();
        if (!done) error = "codex response incomplete: " + r.at("incomplete_details").at("reason").asStr();
        readUsage(r.at("usage"), *this);
    } else if (type == "response.failed" || type == "error") {
        error = wireError(p.at("response"));
        if (error.empty()) error = wireError(p);
        if (error.empty()) error = p.at("message").asStr();
        if (error.empty()) error = "codex stream error";
    }
}

ChatResponse CodexStreamAcc::finish() {
    ChatResponse r;
    static_cast<Usage&>(r) = *this;
    r.text = text;
    r.reasoning = reasoning;
    r.calls = calls;
    r.servedModel = model;
    r.error = error;
    r.replay = json::Object{{"items", items}};
    return r;
}

Result<CodexAuth> codexAuth() {
    auto jwtExp = [](const std::string& jwt) -> long {
        size_t a = jwt.find('.'), b = jwt.find('.', a + 1);
        if (a == std::string::npos || b == std::string::npos) return 0;
        std::string raw;
        if (!base64Decode(std::string_view(jwt).substr(a + 1, b - a - 1), raw)) return 0;
        auto v = json::parse(raw);
        return v.ok ? v.value.at("exp").asInt(0) : 0;
    };
    long now = (long)time(nullptr);
    if (auto t = readFileBounded(homeDir() + "/.codex/auth.json", 1 << 20); t.ok) {
        auto v = json::parse(t.value);
        const auto& tok = v.ok ? v.value.at("tokens") : json::Value();
        std::string access = tok.at("access_token").asStr();
        if (!access.empty() && jwtExp(access) > now + 60)
            return Result<CodexAuth>::Ok({access, tok.at("account_id").asStr()});
    }
    if (auto t = readFileBounded(homeDir() + "/.pi/agent/auth.json", 1 << 20); t.ok) {
        auto v = json::parse(t.value);
        const auto& c = v.ok ? v.value.at("openai-codex") : json::Value();
        if (!c.at("access").asStr().empty() && c.at("expires").asNum(0) / 1000 > now + 60)
            return Result<CodexAuth>::Ok({c.at("access").asStr(), c.at("accountId").asStr()});
    }
    return Result<CodexAuth>::Err("no valid Codex login: run `codex login` (or `codex` once to refresh it)");
}

std::vector<std::string> sseSplit(std::string_view chunk, std::string& carry, SseCursor* cursor) {
    const size_t prior = carry.size();
    carry.append(chunk);
    std::vector<std::string> out;
    size_t consumed = 0;
    // Only newly arrived bytes can complete an event. Do not rescan/rebuild a
    // large unfinished event on every network fragment (quadratic time).
    for (size_t scan = prior ? prior - 1 : 0;;) {
        size_t end = carry.find('\n', scan);
        if (end == std::string::npos) break;
        scan = end + 1;
        bool blank = end == 0 || carry[end - 1] == '\n' ||
            (carry[end - 1] == '\r' && (end == 1 || carry[end - 2] == '\n'));
        if (!blank) continue;
        std::string data;
        for (size_t lineStart = consumed; lineStart < end;) {
            size_t lineEnd = carry.find('\n', lineStart);
            std::string_view line(carry.data() + lineStart, lineEnd - lineStart);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (startsWith(line, "data:")) {
                line.remove_prefix(5);
                if (!line.empty() && line.front() == ' ') line.remove_prefix(1);
                data.append(line);
                data += '\n';
            } else if (cursor && startsWith(line, "id:")) {
                cursor->lastId = trim(line.substr(3));
            } else if (cursor && startsWith(line, "retry:")) {
                cursor->retryMs = std::max(0L, atol(trim(line.substr(6)).c_str()));
            }
            lineStart = lineEnd + 1;
        }
        if (!data.empty()) { data.pop_back(); out.push_back(std::move(data)); }
        consumed = end + 1;
    }
    if (consumed) carry.erase(0, consumed);
    return out;
}

void OpenAiStreamAcc::feed(const json::Value& p) {
    readUsage(p.at("usage"), *this);
    if (model.empty()) model = p.at("model").asStr();  // first chunk wins; "" stays unverified
    if (std::string e = wireError(p); !e.empty()) { error = std::move(e); return; }  // an earlier error stays
    const auto& choices = p.at("choices");
    if (choices.isArr() && choices.size() > 0) {
        if (choices.at(0).at("finish_reason").isStr()) {
            stopReason = choices.at(0).at("finish_reason").asStr();
            done = true;
        }
        const auto& delta = choices.at(0).at("delta");
        readContent(delta.at("content"), text, reasoning);
        readContent(delta.at("refusal"), text, reasoning);  // OpenAI declines in a field of its own
        // Thinking preview shapes (DeepSeek reasoning_content, OpenRouter
        // reasoning / reasoning_details). Replay intact for tool continuation.
        const size_t preview = reasoning.size();
        readContent(delta.at("reasoning_content"), reasoning, reasoning);
        if (reasoning.size() == preview) readContent(delta.at("reasoning"), reasoning, reasoning);
        const bool previewed = reasoning.size() != preview;  // the details repeat the same text
        for (const auto& rd : delta.at("reasoning_details").asArr()) {
            if (!previewed) reasoning += rd.at("text").asStr() + rd.at("summary").asStr();
            addThought(details, rd);
            if (details.size() > 1024) { error = "too many reasoning entries"; return; }
        }
        const auto& tcs = delta.at("tool_calls");
        if (tcs.isArr()) {
            for (const auto& tc : tcs.asArr()) {
                long idx = streamIndex(tc.at("index"));
                if (idx < 0 || idx >= 64) { error = "invalid tool call index"; return; }
                // Streams differ: some resend id/name on every chunk, some
                // reuse one index for parallel calls. A different id at a
                // used index starts a new call instead of gluing JSON together.
                const std::string& id = tc.at("id").asStr();
                if ((size_t)idx >= slot.size()) slot.resize((size_t)idx + 1, SIZE_MAX);
                if (slot[idx] == SIZE_MAX || (!id.empty() && !pend[slot[idx]].id.empty() && id != pend[slot[idx]].id)) {
                    if (pend.size() >= 64) { error = "too many tool calls"; return; }
                    slot[idx] = pend.size();
                    pend.emplace_back();
                }
                Pending& pe = pend[slot[idx]];
                if (pe.id.empty()) pe.id = id;
                const auto& fn = tc.at("function");
                const std::string& name = fn.at("name").asStr();
                if (name != pe.name) pe.name += name;
                if (fn.has("arguments") && fn.at("arguments").isStr())
                    pe.args += fn.at("arguments").asStr();
                if (tc.at("extra_content").isObj()) pe.extra = tc.at("extra_content");
            }
        }
    }
}

ChatResponse OpenAiStreamAcc::finish() {
    ChatResponse r;
    static_cast<Usage&>(r) = *this;
    r.text = text;
    r.reasoning = reasoning;
    r.servedModel = model;
    r.error = error;
    r.stopReason = stopReason;
    r.replay = json::Object{};
    if (!details.empty()) keepThoughts(r.replay.asObj(), details);
    else if (!reasoning.empty()) r.replay.asObj()["reasoning_content"] = reasoning;
    for (auto& pe : pend) {
        if (pe.name.empty() && pe.id.empty()) continue;
        ToolCall tc;
        tc.id = pe.id;
        tc.name = pe.name;
        tc.argsJson = pe.args;
        tc.extra = std::move(pe.extra);
        r.calls.push_back(std::move(tc));
    }
    return r;
}

void AnthropicStreamAcc::feed(const json::Value& p) {
    std::string type = p.at("type").asStr();
    if (type == "error") {
        error = wireError(p);
        if (error.empty()) error = "provider stream error";
        return;
    }
    if (type == "message_stop") done = true;
    if (type == "content_block_start") {
        long idx = streamIndex(p.at("index"), -1);
        if (idx < 0 || idx >= 64) { error = "invalid content block index"; return; }
        if ((size_t)idx >= blocks.size()) blocks.resize((size_t)idx + 1);
        const auto& cb = p.at("content_block");
        if (!cb.isObj()) { error = "invalid content block"; return; }
        blocks[idx].value = cb;
        // Another model took over after a refusal (server-side fallback). What
        // the first one thought and called up to here no longer counts.
        if (cb.at("type").asStr() == "fallback")
            for (long i = 0; i < idx; ++i) if (blocks[i].isTool || isThinking(blocks[i].value)) blocks[i] = {};
        if (cb.at("type").asStr() == "text") text += cb.at("text").asStr();
        if (cb.at("type").asStr() == "thinking") reasoning += cb.at("thinking").asStr();
        if (cb.at("type").asStr() == "tool_use") {
            blocks[(size_t)idx].isTool = true;
            blocks[(size_t)idx].id = cb.at("id").asStr();
            blocks[(size_t)idx].name = cb.at("name").asStr();
        }
    } else if (type == "content_block_delta") {
        long idx = streamIndex(p.at("index"), -1);
        if (idx < 0 || idx >= 64) { error = "invalid content block index"; return; }
        if ((size_t)idx >= blocks.size()) blocks.resize((size_t)idx + 1);
        const auto& d = p.at("delta");
        std::string dt = d.at("type").asStr();
        if (dt == "text_delta")
            text += d.at("text").asStr();
        else if (dt == "input_json_delta")
            blocks[(size_t)idx].input += d.at("partial_json").asStr();
        else if (dt == "thinking_delta") {
            if (d.has("thinking") && d.at("thinking").isStr())
                reasoning += d.at("thinking").asStr();
            auto& value = blocks[idx].value;
            if (value.isNull()) value = json::Object{{"type", "thinking"}};
            if (!value.isObj()) { error = "invalid thinking block"; return; }
            appendTo(value.asObj(), "thinking", d.at("thinking").asStr());
        } else if (dt == "signature_delta") {
            auto& value = blocks[idx].value;
            if (value.isNull()) value = json::Object{{"type", "thinking"}};
            if (!value.isObj()) { error = "invalid thinking block"; return; }
            appendTo(value.asObj(), "signature", d.at("signature").asStr());
        }
    } else if (type == "message_start" || type == "message_delta") {
        if (type == "message_start" && model.empty()) model = p.at("message").at("model").asStr();
        const auto& u = type == "message_start" ? p.at("message").at("usage") : p.at("usage");
        for (const auto& [key, val] : u.asObj()) usage.asObj()[key] = val;
        readUsage(usage, *this);
        if (p.at("delta").has("stop_reason")) stopReason = p.at("delta").at("stop_reason").asStr();
        if (p.at("delta").at("stop_details").isObj()) stopDetail = refusalDetail(p.at("delta").at("stop_details"));
    }
}

ChatResponse AnthropicStreamAcc::finish() {
    ChatResponse r;
    static_cast<Usage&>(r) = *this;
    r.text = text;
    r.reasoning = reasoning;
    r.servedModel = model;
    r.error = error;
    r.stopReason = stopReason;
    r.stopDetail = stopDetail;
    json::Array thinking;
    for (auto& b : blocks) {
        if (isThinking(b.value) || b.value.at("type").asStr() == "fallback") thinking.push_back(b.value);
        if (!b.isTool) continue;
        ToolCall tc;
        tc.id = b.id;
        tc.name = b.name;
        tc.argsJson = b.input.empty() ? json::stringify(b.value.at("input")) : b.input;
        if (tc.argsJson == "null") tc.argsJson = "{}";
        r.calls.push_back(std::move(tc));
    }
    r.replay = json::Object{{"thinking", thinking}};
    return r;
}

Result<ChatResponse> parseOpenAiResponse(const json::Value& v) {
    if (std::string msg = wireError(v); !msg.empty()) return Result<ChatResponse>::Err("provider error: " + msg);
    const auto& choices = v.at("choices");
    if (!choices.isArr() || choices.size() == 0)
        return Result<ChatResponse>::Err("provider error: no choices in response");
    const auto& msg = choices.at(0).at("message");
    ChatResponse r;
    readContent(msg.at("content"), r.text, r.reasoning);
    readContent(msg.at("refusal"), r.text, r.reasoning);
    r.stopReason = choices.at(0).at("finish_reason").asStr();
    r.replay = json::Object{};
    if (msg.has("reasoning_content")) r.replay.asObj()["reasoning_content"] = msg.at("reasoning_content");
    keepThoughts(r.replay.asObj(), msg.at("reasoning_details").asArr());
    const auto& tcs = msg.at("tool_calls");
    if (tcs.isArr()) {
        for (const auto& tc : tcs.asArr()) {
            ToolCall c;
            c.id = tc.at("id").asStr();
            c.name = tc.at("function").at("name").asStr();
            const auto& args = tc.at("function").at("arguments");
            c.argsJson = args.isObj() ? json::stringify(args) : args.asStr();
            if (!c.name.empty()) r.calls.push_back(std::move(c));
        }
    }
    readUsage(v.at("usage"), r);
    r.servedModel = v.at("model").asStr();
    return Result<ChatResponse>::Ok(std::move(r));
}

Result<ChatResponse> parseAnthropicResponse(const json::Value& v) {
    std::string msg = wireError(v);
    if (msg.empty() && v.at("type").asStr() == "error") msg = json::stringify(v).substr(0, 400);
    if (!msg.empty()) return Result<ChatResponse>::Err("provider error: " + msg);
    ChatResponse r;
    r.stopReason = v.at("stop_reason").asStr();
    r.stopDetail = refusalDetail(v.at("stop_details"));
    json::Array thinking;
    for (const auto& b : v.at("content").asArr()) {
        std::string t = b.at("type").asStr();
        if (t == "text")
            r.text += b.at("text").asStr();
        else if (isThinking(b) || t == "fallback") thinking.push_back(b);
        else if (t == "tool_use") {
            ToolCall c;
            c.id = b.at("id").asStr();
            c.name = b.at("name").asStr();
            c.argsJson = json::stringify(b.at("input"));
            r.calls.push_back(std::move(c));
        }
    }
    readUsage(v.at("usage"), r);
    r.servedModel = v.at("model").asStr();
    r.replay = json::Object{{"thinking", thinking}};
    return Result<ChatResponse>::Ok(std::move(r));
}

Result<std::string> providerApiKey(const ProviderCfg& prov) {
    if (prov.protocol == "codex") {
        auto a = codexAuth();
        return a.ok ? Result<std::string>::Ok(a.value.token) : Result<std::string>::Err(a.error);
    }
    // $keyEnv ONLY. No keyfile fallback: a recursive `pocket` inherits keys
    // solely through explicit expose_env passthrough in the user config, so
    // key flow is always a deliberate user decision, never ambient magic.
    if (!prov.keyEnv.empty()) {
        if (const char* v = getenv(prov.keyEnv.c_str())) {
            if (v[0] != '\0') {
                for (const unsigned char* p = (const unsigned char*)v; *p; ++p)
                    if (*p <= 32 || *p >= 127 || *p == '"' || *p == '\\')
                        return Result<std::string>::Err("invalid characters in API key environment variable");
                return Result<std::string>::Ok(v);
            }
        }
    }
    // Local daemons usually run without auth; an empty key means "send no
    // Authorization header at all" (never an empty bearer token).
    if (isLoopbackHttp(prov.baseUrl)) return Result<std::string>::Ok("");
    // No key_env on a remote endpoint: config guarantees a header carries the
    // credential. Resolve it here so an unset one reads as "no key".
    if (prov.keyEnv.empty() && !(prov.headers.empty() && prov.query.empty())) {
        for (const auto* values : {&prov.headers, &prov.query})
            for (const auto& [name, value] : *values)
                if (auto v = expandEnvRefs(value); !v.ok)
                    return Result<std::string>::Err("missing " + name + ": " + v.error);
        return Result<std::string>::Ok("");
    }
    return Result<std::string>::Err("missing API key: export " + prov.keyEnv +
                                    " in your shell (recursive pocket: expose_env it)");
}

bool shouldRetryRequest(int httpCode, bool curlFailed, bool timedOut, bool emitted) {
    if (emitted || timedOut) return false;  // visible output, or hung past max-time
    if (curlFailed) return true;            // connect/DNS/reset: nothing answered
    return httpCode == 429 || httpCode == 500 || httpCode == 502 || httpCode == 503 ||
           httpCode == 504;
}

bool isTransientProviderMessage(const std::string& msg) {
    std::string m = toLower(msg);
    for (const char* k : {"provider returned error", "overloaded", "upstream", "temporarily unavailable",
                          "service unavailable", "bad gateway", "gateway timeout", "rate limit", "rate-limit",
                          "too many requests", "try again", "internal server error", "internal error",
                          "server_error", "no endpoints", "capacity", "timed out", "timeout",
                          "connection reset", "stream ended before completion"})
        if (m.find(k) != std::string::npos) return true;
    return false;
}

long retryDelayMs(int attempt) {
    if (attempt < 1) attempt = 1;
    if (attempt >= 6) return 30000;
    long ms = 1000L << (attempt - 1);  // 1s, 2s, 4s, ...
    return ms > 30000 ? 30000 : ms;
}

long retryAfterMs(const std::string& headers) {
    long delay = 0;
    for (const auto& line : splitLines(headers)) {
        if (startsWith(line, "HTTP/")) delay = 0;
        if (!startsWith(toLower(line), "retry-after:")) continue;
        std::string value = trim(line.substr(12));
        if (value.empty() || value.size() > 9 || value.find_first_not_of("0123456789") != std::string::npos)
            continue;
        delay = std::min(60000L, std::stol(value) * 1000);
    }
    return delay;
}

// ---------------------------------------------------------------------------
// Part 2: curl subprocess execution (argv-based; URL and headers via -K).
// ---------------------------------------------------------------------------
namespace {

std::string joinUrl(const std::string& base, const std::string& path) {
    std::string b = base;
    while (!b.empty() && b.back() == '/') b.pop_back();
    return b + path;
}

// Vendors document their Anthropic-compatible base without the version, the
// way ANTHROPIC_BASE_URL takes it; pocket's own entries include it. Accept both.
std::string anthropicBase(const std::string& base) {
    for (size_t at = base.find('/', base.find("://") + 3); at != std::string::npos; at = base.find('/', at + 1))
        if (base.size() > at + 2 && base[at + 1] == 'v' && isdigit((unsigned char)base[at + 2])) return base;
    return joinUrl(base, "/v1");
}

// Percent-encode everything but RFC 3986 unreserved characters.
std::string urlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') out += (char)c;
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

// Full URL of one endpoint, with the provider's configured query parameters.
Result<std::string> endpointUrl(const ProviderCfg& p, const std::string& path) {
    std::string url = joinUrl(p.protocol == "anthropic" ? anthropicBase(p.baseUrl) : p.baseUrl, path);
    char sep = '?';
    for (const auto& [name, value] : p.query) {
        auto v = expandEnvRefs(value);
        if (!v.ok) return Result<std::string>::Err("provider \"" + p.name + "\" needs " + name + ": " + v.error);
        url += sep + urlEncode(name) + "=" + urlEncode(v.value);
        sep = '&';
    }
    return Result<std::string>::Ok(std::move(url));
}

// All headers of one request, as curl takes them. The user's own replace
// pocket's by name; an empty value drops the header altogether.
Result<std::vector<std::string>> requestHeaders(const ProviderCfg& p, const std::string& key, NamedValues own) {
    using Headers = Result<std::vector<std::string>>;
    if (!key.empty()) {  // loopback daemons may run without auth: never send an empty token
        std::string name = !p.authHeader.empty() ? p.authHeader : p.protocol == "anthropic" ? "x-api-key" : "Authorization";
        own.emplace_back(name, toLower(name) == "authorization" ? "Bearer " + key : key);
    }
    for (const auto& [name, value] : p.headers) {
        auto v = expandEnvRefs(value);
        if (!v.ok) return Headers::Err("provider \"" + p.name + "\" needs " + name + ": " + v.error);
        std::string lower = toLower(name);
        own.erase(std::remove_if(own.begin(), own.end(), [&](const auto& h) { return toLower(h.first) == lower; }), own.end());
        own.emplace_back(name, v.value);
    }
    std::vector<std::string> out;
    for (const auto& [name, value] : own) out.push_back(name + (value.empty() ? ":" : ": " + value));
    return Headers::Ok(std::move(out));
}

// Per-request staging: stateDir()/curl-<pid>-<tag>, mode 0700.
// The state dir is granted to NO child profile, so only the provider-curl
// child (whose profile grants exactly this dir) can read the request; tool
// children can never reach it. Unlinked + rmdir'd after each request.
std::string provStaging(const std::string& tag) {
    if (!ensureDir(stateDir(), 0700).ok) return "";
    std::string d = stateDir() + "/curl-" + std::to_string((long)getpid()) + "-" + tag;
    if (mkdir(d.c_str(), 0700) != 0) return "";
    return d;
}

// One line of curl's config file, which is a small language of its own: text
// from outside is quoted, and control characters could only be an injection.
bool curlOption(std::string& conf, const char* option, const std::string& value) {
    conf.append(option).append(" = \"");
    for (unsigned char c : value) {
        if (c < 32 || c == 127) return false;
        if (c == '\\' || c == '"') conf += '\\';
        conf += (char)c;
    }
    conf += "\"\n";
    return true;
}

int readHttpStatus(const std::string& headers) {
    // Last "HTTP/x ..." line wins (redirects).
    int code = 0;
    for (const std::string& line : splitLines(headers)) {
        if (startsWith(line, "HTTP/")) {
            size_t sp = line.find(' ');
            if (sp != std::string::npos) code = atoi(line.c_str() + sp + 1);
        }
    }
    return code;
}

}  // namespace

HttpReply httpCall(const HttpCall& call) {
    HttpReply reply;
    reply.unsent = true;
    auto fail = [&](std::string why) { reply.error = std::move(why); return std::move(reply); };
    if (call.cancel && call.cancel->load()) { reply.cancelled = true; return fail("cancelled"); }
    // A URL parameter or header may be a credential, and argv is readable
    // through /proc: both reach curl through a pipe, and no file ever holds them.
    std::string conf;
    bool clean = curlOption(conf, "url", call.url);
    for (const auto& h : call.headers) clean = clean && curlOption(conf, "header", h);
    if (!clean) return fail("invalid header characters");
    // curl holds back a body over 1 MiB for a second, waiting for a "100
    // Continue" that HTTP/1.1 model servers do not send.
    conf += "header = \"Expect:\"\n";
    // All staging lives in a per-request parent-only dir: the confined curl is
    // granted exactly this dir, nothing else. (The child-visible session tmp
    // is deliberately unreachable to it.)
    std::string stage = provStaging(randHex(4));
    if (stage.empty()) return fail("cannot stage request");
    const std::string bodyPath = stage + "/req.json", headerPath = stage + "/resp.hdr";
    struct Cleanup {  // also covers a throwing onBody callback
        const std::string &a, &b, &dir;
        ~Cleanup() { unlink(a.c_str()); unlink(b.c_str()); rmdir(dir.c_str()); }
    } cleanup{bodyPath, headerPath, stage};
    if (!call.body.empty() && !writeNewFile(bodyPath, call.body).ok) return fail("cannot stage request");
    SpawnOpts o;
    o.exe = "curl";
    o.stdinData = std::move(conf);
    o.env = providerEnv(stage);
    o.argv = {"curl", "--disable",  // never read ambient ~/.curlrc
              "-sS", "-N",          // no buffering: SSE chunks must reach us as generated
              "--no-progress-meter", "--globoff", "--connect-timeout", std::to_string(call.connectTimeoutSec),
              "--max-time", std::to_string((double)std::max(1L, call.timeoutMs) / 1000), "-K", "-", "-D", headerPath};
    if (!call.method.empty()) o.argv.insert(o.argv.end(), {"-X", call.method});
    if (!call.body.empty()) o.argv.insert(o.argv.end(), {"--data-binary", "@" + bodyPath});
    // HTTPS-only protocol set and modern TLS. Plain http exists only for
    // loopback daemons (config validation), which must not go through a proxy.
    if (isLoopbackHttp(call.url)) o.argv.insert(o.argv.end(), {"--noproxy", "*", "--proto", "=http"});
    else o.argv.insert(o.argv.end(), {"--proto", "=https", "--proto-redir", "=https", "--tlsv1.2"});
    o.timeoutMs = call.timeoutMs + 5000;  // curl enforces its own limit first
    o.outLimit = call.limit;
    o.keepLimit = call.keep;
    o.stopOnLimit = true;
    o.cancel = call.cancel;
    bool enough = false;
    o.enough = &enough;
    if (call.onBody)
        o.onChunk = [&](std::string_view chunk, bool isErr) {
            if (!isErr && !enough && !call.onBody(chunk)) enough = true;
        };
    ChildSpec cs;
    cs.providerCurl = true;
    cs.providerTmp = stage;
    cs.providerRead = certificatePaths();
    o.childSetup = [cs]() { childEnterSandbox(cs); };
    const int64_t begun = nowMs();
    SpawnResult r = spawn(o);
    // curl's codes for failures up to the TLS handshake, and 127 for no curl.
    // 28 is any timeout: the one for connecting comes before the whole time is
    // up. 56 is any broken connection, a proxy that refuses to make one included.
    static constexpr int kNotSent[] = {1, 3, 5, 6, 7, 35, 58, 59, 60, 77, 97, 127};
    reply.unsent = std::find(std::begin(kNotSent), std::end(kNotSent), r.exitCode) != std::end(kNotSent) ||
                   (r.exitCode == 28 && nowMs() - begun < call.timeoutMs - 500) ||
                   (r.exitCode == 56 && r.err.find("CONNECT") != std::string::npos);
    if (auto headers = readFileBounded(headerPath, 1 << 20); headers.ok) reply.headers = std::move(headers.value);
    reply.status = reply.unsent ? 0 : readHttpStatus(reply.headers);  // the proxy's, else
    reply.body = std::move(r.out);
    reply.cancelled = r.cancelled;
    reply.timedOut = r.timedOut || r.exitCode == 28;
    reply.tooLarge = r.truncated;
    if (r.cancelled) return fail("cancelled");
    if (r.truncated) return fail("response exceeds " + std::to_string(call.limit >> 20) + " MiB");
    if (reply.timedOut)
        return fail(reply.unsent ? "timed out: no connection in " + std::to_string(call.connectTimeoutSec) + " s" : "timed out");
    if (!r.stopped && (!r.ok || r.exitCode != 0)) {
        std::string why = trim(r.err).substr(0, 500);
        if (why.empty()) why = r.error;
        return fail(why.empty() ? "curl failed (exit " + std::to_string(r.exitCode) + ")" : why);
    }
    return reply;
}

std::string httpHeader(const std::string& headers, const std::string& name) {
    std::string value, want = toLower(name) + ":";
    for (const auto& line : splitLines(headers)) {
        if (startsWith(line, "HTTP/")) value.clear();  // only the final response counts
        else if (startsWith(toLower(line), want)) value = trim(line.substr(want.size()));
    }
    return value;
}

// Sleep ms in short slices so Ctrl-C also cancels a retry cooldown.
bool sleepCancellable(long ms, std::atomic<bool>* cancel) {
    int64_t end = nowMs() + ms;
    struct timespec ts{0, 50 * 1000 * 1000};
    for (;;) {
        if (cancel && cancel->load()) return false;
        if (nowMs() >= end) return true;
        nanosleep(&ts, nullptr);
    }
}

void sweepRequestFolders() {
    const auto old = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24);
    std::error_code ec;
    for (std::filesystem::directory_iterator it(stateDir(), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code failed;
        if (startsWith(it->path().filename().string(), "curl-") && it->last_write_time(failed) < old && !failed)
            std::filesystem::remove_all(it->path(), failed);
    }
}

bool curlAvailable() {
    SpawnOpts o;
    o.exe = "curl";
    o.env = {"PATH=/usr/bin:/bin"};
    o.argv = {"curl", "--disable", "--version"};
    o.timeoutMs = 5000;
    o.outLimit = 4096;
    SpawnResult r = spawn(o);
    return r.ok && r.exitCode == 0;
}

long parseModelsContext(const std::string& body, const std::string& modelId) {
    const auto models = parseCatalog("", body);
    const CatalogModel* m = catalogFind(models, "", modelId);
    return m ? m->context : -1;
}

Result<std::string> httpRequest(const std::string& url, const std::string& secretHeader,
                                const std::string& body, long timeoutMs,
                                const std::vector<std::string>& headers, std::atomic<bool>* cancel) {
    HttpCall call;
    call.url = url;
    call.headers = headers;
    if (!secretHeader.empty()) call.headers.push_back(secretHeader);
    if (!body.empty()) call.headers.push_back("Content-Type: application/json");
    call.body = body;
    call.timeoutMs = std::clamp(timeoutMs, 1L, 600000L);
    call.cancel = cancel;
    HttpReply r = httpCall(call);
    if (!r.error.empty()) {
        bool known = r.cancelled || r.error == "invalid header characters" || r.error == "cannot stage request";
        return Result<std::string>::Err(known ? r.error : r.timedOut ? "timeout" : r.tooLarge ? "response too large"
                                                                                              : "transport failed");
    }
    if (r.status < 200 || r.status >= 300)
        return Result<std::string>::Err("HTTP " + std::to_string(r.status) + ": " + trim(r.body.substr(0, 300)));
    return Result<std::string>::Ok(std::move(r.body));
}

std::string fetchModelsBody(const ProviderCfg& prov, long timeoutMs, std::atomic<bool>* cancel) {
    struct Entry { std::string body; int64_t expires; };
    static std::map<std::string, Entry> cache;
    static std::mutex mu;
    if (cancel && cancel->load()) return "";
    auto k = providerApiKey(prov);
    if (!k.ok) return "";  // an unset key must not poison later authenticated discovery
    NamedValues own;
    if (prov.protocol == "anthropic") own.emplace_back("anthropic-version", "2023-06-01");
    auto headers = requestHeaders(prov, k.value, std::move(own));
    auto url = endpointUrl(prov, "/models");
    if (!headers.ok || !url.ok) return "";
    std::string key = stateDir() + "\n" + url.value + "\n" + join(headers.value, "\n");
    {
        std::lock_guard<std::mutex> lk(mu);
        auto it = cache.find(key);
        if (it != cache.end() && nowMs() < it->second.expires) return it->second.body;
    }
    auto r = httpRequest(url.value, "", "", timeoutMs, headers.value, cancel);
    std::string catalog = r.ok ? std::move(r.value) : "";
    std::lock_guard<std::mutex> lk(mu);
    size_t bytes = catalog.size();
    for (const auto& [id, entry] : cache) if (id != key) bytes += entry.body.size();
    while (!cache.empty() && (bytes > (16U << 20) || (cache.size() >= 64 && !cache.count(key)))) {
        auto oldest = cache.begin();
        if (oldest->first != key) bytes -= oldest->second.body.size();
        cache.erase(oldest);
    }
    cache[key] = {catalog, nowMs() + (catalog.empty() ? 5000 : 600000)};
    return catalog;
}

long fetchModelContext(const ProviderCfg& prov, const std::string& modelId, std::atomic<bool>* cancel) {
    return parseModelsContext(fetchModelsBody(prov, 5000, cancel), modelId);
}

Result<ChatResponse> chatRequestOnce(const ChatRequest& req, const ChatCallbacks& cb) {
    const ProviderCfg& prov = req.model.provider;
    const std::string& proto = prov.protocol;
    if (proto != "openai" && proto != "anthropic" && proto != "codex")
        return Result<ChatResponse>::Err("unsupported protocol");
    const bool isCodex = proto == "codex", isOpenAi = proto == "openai";
    const bool stream = req.stream || isCodex;  // the Codex backend only streams
    // providerApiKey already reads and parses the Codex credentials to get its
    // token; asking again for the account id doubled a file read plus a JWT
    // decode on every single Codex request.
    std::string key;
    NamedValues own = {{"Content-Type", "application/json"},
                       {"Accept", stream ? "text/event-stream" : "application/json"}};
    if (isCodex) {
        auto a = codexAuth();
        if (!a.ok) return Result<ChatResponse>::Err(a.error);
        key = a.value.token;
        own.insert(own.end(), {{"chatgpt-account-id", a.value.accountId}, {"OpenAI-Beta", "responses=experimental"},
                               {"originator", "codex_cli_rs"}, {"session_id", req.sessionTag}});
    } else {
        auto k = providerApiKey(prov);
        if (!k.ok) return Result<ChatResponse>::Err(k.error);
        key = std::move(k.value);
        if (isOpenAi) own.emplace_back("HTTP-Referer", "https://github.com/yunusemrejr/pocketharness");
        else own.emplace_back("anthropic-version", "2023-06-01");
        const std::string pin = req.model.options.promptCache ? sessionKeyOf(prov) : "";
        if (startsWith(pin, "header:") && !req.sessionTag.empty()) own.emplace_back(pin.substr(7), req.sessionTag);
    }
    auto headers = requestHeaders(prov, key, std::move(own));
    if (!headers.ok) return Result<ChatResponse>::Err(headers.error);
    auto url = endpointUrl(prov, isOpenAi ? "/chat/completions" : isCodex ? "/codex/responses" : "/messages");
    if (!url.ok) return Result<ChatResponse>::Err(url.error);

    HttpCall call;
    call.url = std::move(url.value);
    call.headers = std::move(headers.value);
    call.body = json::stringify(isOpenAi ? buildOpenAiBody(req, true) : isCodex ? buildCodexBody(req) : buildAnthropicBody(req));
    call.connectTimeoutSec = 25;
    call.cancel = cb.cancel;
    // A stream spends a few hundred bytes of framing per token, so a long
    // answer is many times its own size on the wire. It is parsed as it
    // arrives; only the start is kept, for replies that are not a stream.
    call.limit = stream ? 128U << 20 : 8U << 20;
    call.keep = 8U << 20;

    auto finish = [&](Result<ChatResponse> r) {
        if (!r.ok) return r;
        const std::string& stop = r.value.stopReason;
        if (!r.value.error.empty()) return Result<ChatResponse>::Err(r.value.error);
        if (stop == "length" || stop == "max_tokens")
            return Result<ChatResponse>::Err("provider output limit reached; increase model max_tokens (no tools executed)");
        if (stop == "model_context_window_exceeded")
            return Result<ChatResponse>::Err("the reply ran into the model's context window (no tools executed)");
        if (stop == "refusal" || stop == "content_filter")
            return Result<ChatResponse>::Err("the model declined this request" +
                                             (r.value.stopDetail.empty() ? "" : " (" + r.value.stopDetail + ")") +
                                             "; no tools executed. Rephrase it or switch models");
        if (r.value.text.empty() && r.value.calls.empty())
            return Result<ChatResponse>::Err("empty response from provider");
        // A malformed call is answered as a failed tool result, never by
        // ending the turn: the model re-issues it on the next round.
        auto& calls = r.value.calls;
        calls.erase(std::remove_if(calls.begin(), calls.end(), [](const ToolCall& c) { return trim(c.name).empty(); }),
                    calls.end());
        if (calls.size() > 64) calls.resize(64);
        if (r.value.text.empty() && calls.empty()) return Result<ChatResponse>::Err("empty response from provider");
        std::vector<std::string> ids;
        for (auto& c : calls) {
            c.name = trim(c.name);
            if (c.id.empty() || std::find(ids.begin(), ids.end(), c.id) != ids.end())
                c.id = "call-" + randHex(8);  // keyless local adapters, reused ids
            ids.push_back(c.id);
            std::string why;
            std::string fixed = repairToolArgs(c.argsJson, &why);
            if (fixed.empty()) {
                c.argsJson = "{}";
                c.invalid = c.name + ": arguments were not usable JSON (" + why +
                            "); nothing ran. Re-issue the call with one complete JSON object; "
                            "split very large content across several smaller edits.";
            } else c.argsJson = fixed;
        }
        if (r.value.replay.isObj()) {
            auto& replay = r.value.replay.asObj();
            replay["model"] = modelKey(req.model);
            for (auto& c : calls)
                if (!c.extra.isNull()) {
                    if (!replay.count("tool_extra")) replay["tool_extra"] = json::obj();
                    replay["tool_extra"].asObj()[c.id] = std::move(c.extra);
                    c.extra = nullptr;
                }
        }
        return r;
    };

    // True when a retry after `ms` of backoff still leaves time for an attempt.
    auto fits = [&](long ms) { return req.deadlineAtMs <= 0 || nowMs() + ms + 2000 < req.deadlineAtMs; };
    for (int attempt = 0;; ++attempt) {
        if (cb.cancel && cb.cancel->load()) return Result<ChatResponse>::Err("cancelled");
        long maxSec = prov.timeoutSec;
        if (req.deadlineAtMs > 0) {
            long remaining = (long)(req.deadlineAtMs - nowMs());
            if (remaining < 2000) return Result<ChatResponse>::Err("request deadline exceeded");
            maxSec = std::min(maxSec, remaining / 1000);
        }
        call.timeoutMs = maxSec * 1000;

        std::string sseCarry;
        OpenAiStreamAcc oacc;
        AnthropicStreamAcc aacc;
        CodexStreamAcc cacc;
        auto curText = [&]() -> const std::string& { return isOpenAi ? oacc.text : isCodex ? cacc.text : aacc.text; };
        auto curReason = [&]() -> const std::string& {
            return isOpenAi ? oacc.reasoning : isCodex ? cacc.reasoning : aacc.reasoning;
        };
        bool emitted = false;  // any token reached the UI: retries would duplicate it
        auto onStream = [&](std::string_view chunk) {
            for (const std::string& payload : sseSplit(chunk, sseCarry)) {
                if (payload == "[DONE]") { oacc.done = true; continue; }
                if (payload.empty()) continue;
                auto v = json::parseWire(payload);
                if (!v.ok) { oacc.error = aacc.error = cacc.error = "invalid JSON in provider stream"; continue; }
                size_t before = curText().size();
                size_t rBefore = curReason().size();
                if (isOpenAi) oacc.feed(v.value);
                else if (isCodex) cacc.feed(v.value);
                else aacc.feed(v.value);
                if (size_t after = curText().size(); after > before) {
                    emitted = true;
                    if (cb.onToken) cb.onToken(std::string_view(curText()).substr(before, after - before));
                }
                if (size_t after = curReason().size(); after > rBefore) {
                    emitted = true;
                    if (cb.onReasoning) cb.onReasoning(std::string_view(curReason()).substr(rBefore, after - rBefore));
                }
            }
            return true;
        };
        if (stream) call.onBody = onStream;

        HttpReply r = httpCall(call);
        // Capture a final event even if the gateway omitted the blank line.
        // Metering must happen before every early return and internal retry.
        if (stream && !sseCarry.empty()) onStream("\n\n");
        if (cb.onUsage) {
            ChatResponse usage;
            if (stream) {
                static_cast<Usage&>(usage) = isOpenAi ? (const Usage&)oacc : isCodex ? (const Usage&)cacc : (const Usage&)aacc;
                usage.servedModel = isOpenAi ? oacc.model : isCodex ? cacc.model : aacc.model;
            }
            // Covers nonstreaming requests, plain JSON gateways ignoring
            // stream:true, and error responses which still report a bill.
            auto plain = json::parseWire(r.body);
            if (plain.ok) {
                readUsage(plain.value.at("usage"), usage);
                if (usage.servedModel.empty()) usage.servedModel = plain.value.at("model").asStr();
                if (isCodex) readUsage(plain.value.at("response").at("usage"), usage);
            }
            cb.onUsage(usage);
        }
        if (r.cancelled) return Result<ChatResponse>::Err("cancelled");
        if (r.tooLarge) return Result<ChatResponse>::Err("provider " + r.error);
        const bool timedOut = r.timedOut, transportFailed = !r.error.empty();
        const int http = r.status;
        long retryAfter = retryAfterMs(r.headers);
        std::string failMsg;
        if (timedOut) failMsg = "provider request " + r.error;
        else if (transportFailed) failMsg = r.error;
        else if (http != 0 && (http < 200 || http >= 300)) {
            failMsg = "HTTP " + std::to_string(http);
            // Error bodies are JSON, or JSON framed as an SSE event.
            std::string blob = r.body, carry;
            for (std::string& p : sseSplit(blob + "\n\n", carry))
                if (!p.empty() && p != "[DONE]") { blob = std::move(p); break; }
            auto v = json::parseWire(blob);
            std::string why = v.ok ? wireError(v.value) : trim(blob).substr(0, 300);
            if (why.empty() && v.ok) why = v.value.at("message").asStr();
            if (why.empty() && v.ok) {  // FastAPI servers: one text, or where and what of every fault
                const auto& detail = v.value.at("detail");
                why = detail.asStr();
                for (const auto& fault : detail.asArr()) {
                    if (!why.empty()) why += "; ";
                    for (const auto& step : fault.at("loc").asArr())
                        if (step.asStr() != "body") why += (step.isStr() ? step.asStr() : std::to_string(step.asInt())) + ".";
                    if (why.ends_with('.')) why.back() = ':', why += ' ';
                    why += fault.at("msg").asStr();
                }
            }
            if (!why.empty()) failMsg += ": " + why.substr(0, 800);
        }
        if (!failMsg.empty()) {
            // Gateway codes (408/409/425/52x) and "Provider returned error"-style
            // bodies are upstream hiccups, never payload faults.
            bool gateway = http == 408 || http == 409 || http == 425 || (http >= 520 && http <= 529) ||
                           (http != 400 && http != 401 && http != 403 && http != 404 && http != 413 &&
                            http != 422 && isTransientProviderMessage(failMsg.substr(std::min<size_t>(8, failMsg.size()))));
            bool retry = attempt + 1 < kChatMaxAttempts && !isContextOverflow(failMsg) &&
                         (shouldRetryRequest(http, transportFailed, timedOut, emitted) || (gateway && !emitted && !timedOut));
            long ms = std::max(retryDelayMs(attempt + 1), retryAfter);
            if (retry && !fits(ms)) failMsg += " (request deadline reached; not retrying)";
            if (!retry || !fits(ms)) return Result<ChatResponse>::Err(failMsg);
            if (cb.onNotice)
                cb.onNotice("request failed (" + failMsg.substr(0, 120) + "); retry " +
                            std::to_string(attempt + 2) + "/" +
                            std::to_string(kChatMaxAttempts) + " in " +
                            std::to_string(ms / 1000) + "s");
            if (!sleepCancellable(ms, cb.cancel))
                return Result<ChatResponse>::Err("cancelled");
            continue;
        }

        // Upstream hiccups that arrive inside an HTTP 200 (error event, JSON
        // error body, truncated stream) retry like a 5xx while nothing
        // visible was emitted; otherwise the turn would fail outright.
        auto retryInBand = [&](const std::string& err) {
            if (emitted || attempt + 1 >= kChatMaxAttempts || !isTransientProviderMessage(err)) return false;
            long ms = retryDelayMs(attempt + 1);
            if (!fits(ms)) return false;
            if (cb.onNotice)
                cb.onNotice("provider error (" + err.substr(0, 120) + "); retry " + std::to_string(attempt + 2) +
                            "/" + std::to_string(kChatMaxAttempts) + " in " + std::to_string(ms / 1000) + "s");
            return true;
        };
        if (stream) {
            ChatResponse resp = isOpenAi ? oacc.finish() : isCodex ? cacc.finish() : aacc.finish();
            std::string err = resp.error;
            if (err.empty() && resp.text.empty() && resp.calls.empty() && resp.stopReason.empty() && !r.body.empty()) {
                // Some gateways ignore stream:true and return plain JSON.
                auto v = json::parseWire(r.body);
                if (v.ok) {
                    auto parsed = finish(isOpenAi ? parseOpenAiResponse(v.value) : parseAnthropicResponse(v.value));
                    if (parsed.ok) {
                        if (cb.onToken) cb.onToken(parsed.value.text);
                        return parsed;
                    }
                    err = parsed.error;
                } else {
                    err = "empty response from provider";
                }
            }
            if (err.empty() && !(isOpenAi ? oacc.done : isCodex ? cacc.done : aacc.done))
                err = "provider stream ended before completion (no tools executed)";
            if (err.empty()) return finish(Result<ChatResponse>::Ok(std::move(resp)));
            if (!retryInBand(err)) return Result<ChatResponse>::Err(err);
            if (!sleepCancellable(retryDelayMs(attempt + 1), cb.cancel)) return Result<ChatResponse>::Err("cancelled");
            continue;
        }
        auto v = json::parseWire(r.body);
        if (!v.ok) return Result<ChatResponse>::Err("invalid JSON from provider: " + v.error);
        auto parsed = finish(isOpenAi ? parseOpenAiResponse(v.value) : parseAnthropicResponse(v.value));
        if (parsed.ok || !retryInBand(parsed.error)) return parsed;
        if (!sleepCancellable(retryDelayMs(attempt + 1), cb.cancel)) return Result<ChatResponse>::Err("cancelled");
    }
}

bool applyQuirk(ModelOptions& o, const std::string& quirk) {
    auto set = [](auto& field, auto value) {
        bool changed = !(field == value);
        field = std::move(value);
        return changed;
    };
    using S = std::string;
    if (quirk == "no_reasoning" || quirk == "no_thinking_controls") return set(o.reasoning, S("none"));
    if (quirk == "adaptive_thinking") return set(o.reasoning, S("adaptive"));
    if (quirk == "budget_thinking") return set(o.reasoning, S("budget"));
    if (quirk == "no_thinking_display") return set(o.thinkingDisplay, false);
    if (quirk == "no_stream_usage") return set(o.streamUsage, false);
    if (quirk == "no_cache_marks") return set(o.promptCache, false);
    if (quirk == "no_cache_ttl") return set(o.cacheTtl, S());
    if (quirk == "no_cache_opt_out") return set(o.cacheOptOut, false);
    if (quirk == "max_tokens" || quirk == "max_completion_tokens") return set(o.tokenParameter, quirk);
    if (startsWith(quirk, "efforts=")) return set(o.efforts, quirk.substr(8));
    if (startsWith(quirk, "max_output=")) return set(o.maxOutput, atol(quirk.c_str() + 11));
    return false;
}

namespace {
// Read off the body itself, so this can never disagree with the builders. Only
// rejected requests pay for building it again.
SentFeatures sentFeatures(const ChatRequest& req) {
    const std::string& proto = req.model.provider.protocol;
    const json::Value b = proto == "openai" ? buildOpenAiBody(req) : proto == "codex" ? buildCodexBody(req)
                                                                                       : buildAnthropicBody(req);
    SentFeatures s;
    if (b.has("max_completion_tokens")) s.tokenParameter = "max_completion_tokens";
    s.maxTokens = b.at(s.tokenParameter).asInt(0);
    s.effort = b.at("reasoning_effort").asStr() + b.at("reasoning").at("effort").asStr() + b.at("output_config").at("effort").asStr();
    s.efforts = req.model.options.efforts;
    s.thinking = b.at("thinking").at("type").asStr();
    s.display = b.at("thinking").has("display");
    s.reasoning = !s.effort.empty() || !s.thinking.empty() || b.has("reasoning");
    s.cacheMarks = wantsCacheMarks(req);
    s.cacheTtl = s.cacheMarks && !req.model.options.cacheTtl.empty();
    const std::string self = modelKey(req.model);
    s.replay = !req.dropReplay && std::any_of(req.messages.begin(), req.messages.end(), [&](const ChatMessage& m) {
        return m.replay.at("model").asStr() == self;
    });
    return s;
}
}  // namespace

Result<ChatResponse> chatRequest(const ChatRequest& original, const ChatCallbacks& callbacks) {
    // Some providers quote what they reject, and errors end up in session files.
    auto hide = [&](std::string text) {
        const ProviderCfg& p = original.model.provider;
        Secrets secrets;
        if (auto key = providerApiKey(p); key.ok) secrets.add("key", {{p.keyEnv, key.value}});
        for (const auto* values : {&p.headers, &p.query})
            for (const auto& [name, value] : *values) {
                NamedValues used;
                (void)expandEnvRefs(value, &used);
                secrets.add(name, used);
            }
        return secrets.hide(std::move(text));
    };
    ChatCallbacks cb = callbacks;
    if (cb.onNotice) cb.onNotice = [&](const std::string& text) { callbacks.onNotice(hide(text)); };
    // Learned wire quirks apply before the first attempt; a recognizable 400
    // teaches a new one and retries once per quirk. Nothing to configure.
    ChatRequest req = original;
    if (req.thinking == "adaptive") req.thinking = "medium";  // callers without per-round state
    const std::string key = modelKey(req.model);
    const bool anthropic = req.model.provider.protocol == "anthropic";
    const ClaudeTraits claude = claudeTraits(req.model.model);
    // Some stored "no_reasoning" verdicts came from pocket's own mistakes, not
    // from the model: DeepSeek's reasoning-replay 400 (fixed since 0.7.2), and
    // token budgets sent to Claude versions that only take an effort.
    const bool alwaysReasons = isDeepSeek(req.model) || (anthropic && claude.effort);
    for (const auto& q : brainQuirks(key))
        if (!(q == "no_reasoning" && alwaysReasons)) applyQuirk(req.model.options, q);
    bool formRefused = false;
    for (int learned = 0;; ++learned) {
        int64_t t0 = nowMs();
        auto r = chatRequestOnce(req, cb);
        if (!r.ok) r.error = hide(std::move(r.error));
        r.value.replayDropped = r.ok && req.dropReplay && !original.dropReplay;
        bool payloadFault = !r.ok && startsWith(r.error, "HTTP 4") && !startsWith(r.error, "HTTP 429");
        if (r.ok || (!payloadFault && r.error != "cancelled"))
            brainNoteHealth(brainRouteKey(req.model.provider.name, req.model.model, req.model.routing), r.ok, (long)(nowMs() - t0));
        if (r.ok || learned >= 6) return r;  // every lesson leaves less to refuse
        const ModelOptions& o = req.model.options;
        // A stale catalog can miss that reasoning is mandatory: lower it
        // instead of learning "no_reasoning" (which means default=max effort).
        if (o.thinkOff == "disable" && toLower(r.error).find("mandatory") != std::string::npos) {
            req.model.options.thinkOff = "low";
            continue;
        }
        if (!payloadFault) return r;
        const SentFeatures sent = sentFeatures(req);
        std::string q = quirkFromError(r.error, sent);
        // Neither way to ask for thinking suits: ask for nothing rather than take turns.
        if (q == "adaptive_thinking" || q == "budget_thinking") {
            if (formRefused) q = "no_thinking_controls";
            formRefused = true;
        }
        if (q == "drop_replay_once") {
            // Stored reasoning is only valid in the exact history it was made
            // in. The conversation survives without it; the reply is not worth
            // losing over it.
            req.dropReplay = true;
            if (sent.thinking == "enabled") req.thinking = "off";  // older models want their blocks back otherwise
            if (cb.onNotice) cb.onNotice(key + " rejected its earlier reasoning; retrying without it");
            continue;
        }
        if (q == "thinking_off_once" && req.thinking != "off") {
            req.thinking = "off";
            if (cb.onNotice) cb.onNotice(key + " rejected the replayed reasoning; retrying this request without thinking");
            continue;
        }
        if (q.empty() || q == "thinking_off_once") return r;
        // Not worth a retry, or a lesson, when nothing would change by it.
        if ((q == "no_reasoning" && alwaysReasons) || !applyQuirk(req.model.options, q)) return r;
        brainNoteQuirk(key, q);
        if (cb.onNotice) cb.onNotice("learned " + key + " quirk: " + q + "; retrying");
    }
}

}  // namespace pocket
