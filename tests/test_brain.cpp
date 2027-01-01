// PocketHarness tests - native intelligence, catalog, overseer, codex wire.
#include "mini.h"

#include <algorithm>
#include <cmath>
#include <thread>
#include <vector>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../src/agent.h"
#include "../src/brain.h"
#include "../src/catalog.h"
#include "../src/config.h"
#include "../src/oversee.h"
#include "../src/sandbox.h"
#include "../src/tools.h"
#include "../src/tui.h"
#include "../src/wisdom.h"

using namespace pocket;
using namespace pocket::test;

TEST(brain_Fuzzy_Ranks_Substring_Then_Typos) {
    CHECK(fuzzyScore("glm", "orcarouter:z-ai/glm-5.3-flash") == 1);
    CHECK(fuzzyScore("glm flsh", "orcarouter:z-ai/glm-5.3-flash") > 0.5);  // typo still lands
    CHECK(fuzzyScore("deep", "orcarouter:z-ai/glm-5.3-flash") < 0.35);
    std::vector<std::string> labels = {"anthropic:claude", "deepseek:deepseek-flash", "openrouter:z-ai/glm-5.3-flash"};
    auto r = fuzzyRank(labels, "dpsk flash");
    CHECK(!r.empty() && r[0] == 1);
    CHECK(fuzzyRank(labels, "").size() == 3);
    return "";
}

TEST(brain_Bm25_Prefers_Rare_Matching_Terms) {
    auto s = bm25({"react ui components and css layout", "postgres database migrations", "css css css"},
                  "database migration postgres");
    CHECK(s[1] > s[0] && s[1] > s[2] && s[0] == 0);
    return "";
}

TEST(brain_Bm25_Preserves_Scores_And_Query_Bounds) {
    auto scores = bm25({"alpha alpha beta", "beta", "", "gamma alpha"}, "alpha alpha absent beta");
    const double avg = 1.5;
    auto contribution = [&](double frequency, double length, double df) {
        return std::log((4 - df + 0.5) / (df + 0.5) + 1) * frequency * 2.2 /
               (frequency + 1.2 * (0.25 + 0.75 * length / avg));
    };
    CHECK(std::abs(scores[0] - (contribution(2, 3, 2) + contribution(1, 3, 2))) < 1e-12);
    CHECK(std::abs(scores[1] - contribution(1, 1, 2)) < 1e-12);
    CHECK_EQ(scores[2], 0.0);
    CHECK(std::abs(scores[3] - contribution(1, 2, 2)) < 1e-12);
    CHECK_EQ(bm25({"alpha", "beta"}, " "), std::vector<double>({0, 0}));
    CHECK(bm25({}, "alpha").empty());
    std::string largeQuery;
    for (int i = 0; i < 5000; ++i) largeQuery += "missing" + std::to_string(i) + " ";
    CHECK_EQ(bm25(std::vector<std::string>(100, "small document"), largeQuery), std::vector<double>(100, 0));
    return "";
}

TEST(wisdom_Project_Memory_Is_Relevant_Attributed_Bounded_And_Current) {
    std::string workspace = makeTempDir("pocket-memory");
    struct Cleanup { std::string path; ~Cleanup() { rmRf(path); } } cleanup{workspace};
    CHECK(ensureDir(workspace + "/.pocket/notes").ok);
    std::string path = workspace + "/.pocket/memory.md";
    CHECK(atomicWriteFile(path, "# API migration\nAuthentication migration must preserve mobile clients.\n\n# Artwork\nUse the supplied illustration.\n").ok);
    auto memory = projectMemory(workspace, "fix authentication migration");
    CHECK(memory.ok && memory.value.find(".pocket/memory.md:1") != std::string::npos);
    CHECK(memory.value.find("preserve mobile clients") != std::string::npos);
    CHECK(memory.value.find("Artwork") == std::string::npos);
    CHECK(projectMemory(workspace, "continue").value.empty());
    CHECK(projectMemory(workspace, "authentication authentication").value.empty());
    CHECK(projectMemory(workspace, "weather forecast").value.empty());
    CHECK(projectMemory(workspace, "authentication migration", 10).value.empty());
    CHECK(atomicWriteFile(path, "# API migration\nAuthentication migration now supports documented v2 responses.\n").ok);
    auto changed = projectMemory(workspace, "authentication migration");
    CHECK(changed.value.find("documented v2") != std::string::npos && changed.value.find("mobile clients") == std::string::npos);
    CHECK(atomicWriteFile(workspace + "/.pocket/notes/private.md", "authentication migration key: sk-or-" + std::string(32, 'x')).ok);
    CHECK(projectMemory(workspace, "authentication migration").value.find("sk-or-") == std::string::npos);
    CHECK(atomicWriteFile(path, std::string(32769, 'a')).ok);
    CHECK(!projectMemory(workspace, "authentication migration").ok);
    return "";
}

TEST(oversee_Project_Memory_Contents_Stay_Out_Of_Frozen_Awareness) {
    std::string workspace = makeTempDir("pocket-awareness-memory");
    struct Cleanup { std::string path; ~Cleanup() { rmRf(path); } } cleanup{workspace};
    CHECK(ensureDir(workspace + "/.pocket").ok);
    CHECK(atomicWriteFile(workspace + "/.pocket/memory.md", "UNRELATED_PRIVATE_NOTE sk-or-" + std::string(32, 'x')).ok);
    std::string awareness = awarenessBlock(workspace, defaultConfig(), false, false, false, 100);
    CHECK(awareness.find("UNRELATED_PRIVATE_NOTE") == std::string::npos && awareness.find("sk-or-") == std::string::npos);
    CHECK(awareness.find("pocket kit memory QUERY") != std::string::npos);
    return "";
}

TEST(wisdom_Project_Memory_Rejects_Links_And_Excess_Files_And_Keeps_Fences) {
    std::string workspace = makeTempDir("pocket-memory-bounds");
    struct Cleanup { std::string path; ~Cleanup() { rmRf(path); } } cleanup{workspace};
    CHECK(ensureDir(workspace + "/.pocket/notes").ok);
    CHECK(atomicWriteFile(workspace + "/outside.md", "authentication migration evidence").ok);
    CHECK(symlink("../outside.md", (workspace + "/.pocket/memory.md").c_str()) == 0);
    CHECK(!projectMemory(workspace, "authentication migration").ok);
    CHECK(unlink((workspace + "/.pocket/memory.md").c_str()) == 0);
    CHECK(atomicWriteFile(workspace + "/.pocket/memory.md", "# Authentication migration\n```sh\n# Keep example intact\n~~~\n# Another example comment\n```\nPreserve this whole section.\n").ok);
    auto memory = projectMemory(workspace, "authentication migration");
    CHECK(memory.ok && memory.value.find("Preserve this whole section") != std::string::npos);
    for (int i = 0; i < 16; ++i) CHECK(atomicWriteFile(workspace + "/.pocket/notes/" + std::to_string(i) + ".md", "note").ok);
    CHECK(!projectMemory(workspace, "authentication migration").ok);
    return "";
}

TEST(brain_Stop_Classifier_Separates_Done_Announce_Permission) {
    CHECK(classifyStop("All tests pass and the build is clean.").kind == StopKind::Done);
    CHECK(classifyStop("Now let me run the test suite to check.").kind == StopKind::Announce);
    CHECK(classifyStop("Would you like me to go ahead and apply these changes?").kind == StopKind::Permission);
    auto g = classifyStop("Fixed the parser bug and added a regression test; all 12 tests pass.");
    CHECK(g.kind == StopKind::Done && g.p > 0.8);
    return "";
}

TEST(brain_Task_Policy_Scales_With_Risk_Uncertainty_And_Observed_Work) {
    auto simple = taskPolicy("Please make the project title say Pocket Harness.");
    CHECK(simple.scale == TaskScale::Simple && simple.fastModel && !simple.planningBrief && simple.thinking == "low");
    auto uncertain = taskPolicy("Diagnose the intermittent parser regression");
    CHECK(uncertain.scale == TaskScale::Standard && !uncertain.fastModel && uncertain.thinking == "medium");
    auto complex = taskPolicy("Implement the migration across modules and benchmark correctness");
    CHECK(complex.scale == TaskScale::Complex && complex.planningBrief && complex.reviewers == 3);
    auto risky = taskPolicy("Deploy the production authentication change");
    CHECK(risky.scale == TaskScale::Critical && risky.thinking == "high" && !risky.fastModel);
    auto failed = taskPolicy("Read the title", {2, 0, 2, 2});
    CHECK(failed.scale == TaskScale::Standard && failed.thinking == "high" && !failed.fastModel);
    auto broad = taskPolicy("Fix the title", {0, 4, 6, 0});
    CHECK(broad.scale == TaskScale::Complex && broad.reviewers == 3);
    TaskObservation riskyAction;
    riskyAction.actionScale = TaskScale::Critical;
    CHECK(taskPolicy("Read the title", riskyAction).scale == TaskScale::Critical);
    CHECK(taskPolicy("Fine-tune a language model with QLoRA in Google Colab").scale == TaskScale::Complex);
    CHECK(taskPolicy("Create an animation with music and a voiceover").scale == TaskScale::Complex);
    CHECK(taskPolicy("Fix the save bug").workspaceWork);
    CHECK(!taskPolicy("How do I fix the save bug?").workspaceWork);
    CHECK(!taskPolicy("Write a short poem about rain").workspaceWork);
    return "";
}

TEST(brain_Quirks_Learned_From_400s_Persist) {
    std::string home = makeTempDir("pocket-brain");
    HomeGuard hg(home);
    SentFeatures none, effort;
    effort.reasoning = true;
    effort.effort = "high";
    CHECK(quirkFromError("HTTP 400: reasoning_effort is not supported", effort) == "no_reasoning");
    CHECK(quirkFromError("HTTP 400: reasoning_effort is not supported", none) == "");
    CHECK(quirkFromError("HTTP 400: Unrecognized field stream_options", none) == "no_stream_usage");
    CHECK(quirkFromError("HTTP 400: use max_completion_tokens instead", none) == "max_completion_tokens");
    CHECK(quirkFromError("HTTP 500: reasoning exploded", effort) == "");
    CHECK(quirkFromError("HTTP 400: The `reasoning_content` in the thinking mode must be passed back to the API.", effort) ==
          "thinking_off_once");
    brainNoteQuirk("p:m", "no_reasoning");
    brainNoteQuirk("p:m", "no_reasoning");  // idempotent
    CHECK(brainQuirks("p:m").size() == 1);
    ModelOptions o;
    applyQuirk(o, "no_reasoning");
    applyQuirk(o, "no_stream_usage");
    CHECK(o.reasoning == "none" && !o.streamUsage);
    CHECK(!applyQuirk(o, "no_reasoning"));  // changes nothing: a retry would fail the same way
    CHECK(!applyQuirk(o, "quirk_from_a_newer_version"));
    brainNoteHealth("prov", false, 100);
    CHECK(brainHealth("prov") < 1 && brainHealth("unknown") == 1);
    rmRf(home);
    return "";
}

TEST(brain_Quirks_Tell_A_Wrong_Level_From_A_Missing_Capability) {
    SentFeatures s;
    s.reasoning = true;
    s.effort = "max";
    // The levels that work are named: keep the knob, use those.
    CHECK_EQ(quirkFromError("HTTP 400: Unsupported value: 'reasoning_effort' does not support 'max' with this model. "
                            "Supported values are: 'low', 'medium', and 'high'.", s), std::string("efforts=low,medium,high"));
    CHECK_EQ(quirkFromError("HTTP 400: reasoning_effort: invalid value 'max'", s), std::string("efforts=low,medium,high"));
    // Naming the token limit is not naming a level.
    s.effort = "high";
    CHECK_EQ(quirkFromError("HTTP 400: Unrecognized argument reasoning_effort (max_tokens is fine)", s), std::string("no_reasoning"));
    // Claude moved from a token budget to an effort; both directions correct themselves.
    s.thinking = "enabled";
    s.effort.clear();
    CHECK_EQ(quirkFromError("HTTP 400: \"thinking.type.enabled\" is not supported for this model. Use \"thinking.type.adaptive\" "
                            "and \"output_config.effort\" to control thinking behavior.", s), std::string("adaptive_thinking"));
    s.thinking = "adaptive";
    s.effort = "high";
    CHECK_EQ(quirkFromError("HTTP 400: adaptive thinking is not supported on this model", s), std::string("budget_thinking"));
    CHECK_EQ(quirkFromError("HTTP 400: This model does not support the effort parameter.", s), std::string("budget_thinking"));
    ModelOptions o;
    CHECK(applyQuirk(o, "adaptive_thinking") && o.reasoning == "adaptive");
    CHECK(applyQuirk(o, "budget_thinking") && o.reasoning == "budget");
    return "";
}

TEST(brain_Quirks_Read_The_Output_Limit) {
    SentFeatures sent;
    sent.maxTokens = 524288;
    auto cap = [&](const std::string& err) { return quirkFromError("HTTP 400: " + err, sent); };
    CHECK_EQ(cap("max_tokens: 524288 > 128000, which is the maximum allowed number of output tokens for claude-opus-4-20250514"),
             std::string("max_output=128000"));
    CHECK_EQ(cap("max_tokens is too large: 524288. This model supports at most 16,384 completion tokens, whereas you provided 524288."),
             std::string("max_output=16384"));
    CHECK_EQ(cap("Invalid max_tokens value, the valid range of max_tokens is [1, 8192]"), std::string("max_output=8192"));
    CHECK_EQ(cap("it has a maxOutputTokens value of 524288 but the supported range is from 1 (inclusive) to 65537 (exclusive)."),
             std::string("max_output=65536"));
    // Naming the parameter that was used is not a request for the other one.
    sent.tokenParameter = "max_completion_tokens";
    CHECK_EQ(cap("`max_completion_tokens` must be less than or equal to `32768`, the maximum value for this model is less than the `context_window`"),
             std::string("max_output=32768"));
    CHECK_EQ(cap("Unsupported parameter: 'max_completion_tokens'"), std::string("max_tokens"));
    // Prompt and reply together: shortening the reply is not the lesson.
    CHECK_EQ(cap("'max_tokens' is too large: 524288. This model's maximum context length is 32768 tokens and your request has 30000 input tokens"),
             std::string());
    CHECK_EQ(cap("input length and `max_tokens` exceed context limit: 7000 + 64000 > 65536, decrease input length or `max_tokens`"), std::string());
    CHECK_EQ(cap("max_tokens must be an integer for glm-4.5-2024 and v3.2048"), std::string());
    // Numbers that are no limits: status and error codes, what works without a stream.
    CHECK_EQ(cap("<400> InternalError.Algo.InvalidParameter: Range of max_tokens should be [1, 65536]"), std::string("max_output=65536"));
    CHECK_EQ(cap("invalid params, max_tokens is invalid (2013)"), std::string());
    CHECK_EQ(cap("Requests with max_tokens > 4096 must have stream=true"), std::string());
    sent.tokenParameter = "max_tokens";
    CHECK_EQ(cap("litellm.BadRequestError: OpenAIException - Error code: 400 - {'error': {'message': \"Unsupported parameter: 'max_tokens' is not "
                 "supported with this model. Use 'max_completion_tokens' instead.\", 'type': 'invalid_request_error', 'param': 'max_tokens'}}"),
             std::string("max_completion_tokens"));

    std::string home = makeTempDir("pocket-output-cap");
    HomeGuard guard(home);
    brainNoteQuirk("p:m", "max_output=16384");
    brainNoteQuirk("p:m", "no_stream_usage");
    brainNoteQuirk("p:m", "max_output=8192");  // a newer answer replaces the older one
    auto known = brainQuirks("p:m");
    CHECK_EQ(known.size(), (size_t)2);
    CHECK(std::find(known.begin(), known.end(), "max_output=8192") != known.end());
    ChatRequest req;
    req.model = resolveModel(defaultConfig(), "glm").value;
    req.maxTokens = 65536;
    CHECK(applyQuirk(req.model.options, "max_output=8192") && !applyQuirk(req.model.options, "max_output=8192"));
    CHECK_EQ(buildOpenAiBody(req).at("max_tokens").asInt(), 8192L);
    CHECK_EQ(buildAnthropicBody(req).at("max_tokens").asInt(), 8192L);
    rmRf(home);
    return "";
}

TEST(brain_Quirks_Never_Blame_The_Model_For_Its_History) {
    SentFeatures s;
    s.reasoning = s.replay = true;
    s.thinking = "adaptive";
    s.effort = "medium";
    const std::string bound = "HTTP 400: messages.5.content.0: Invalid `signature` in `thinking` block. "
                              "The block is bound to a different conversation.";
    CHECK_EQ(quirkFromError(bound, s), std::string("drop_replay_once"));
    CHECK_EQ(quirkFromError("HTTP 400: messages.3.content.1: `thinking` or `redacted_thinking` blocks in the latest "
                            "assistant message cannot be modified.", s), std::string("drop_replay_once"));
    CHECK_EQ(quirkFromError("HTTP 400: messages.1.content.0.type: Expected `thinking` or `redacted_thinking`, but found `tool_use`. "
                            "When `thinking` is enabled, a final `assistant` message must start with a thinking block.", s),
             std::string("thinking_off_once"));
    // Cache markers are given up one step at a time.
    s = {};
    s.cacheMarks = s.cacheTtl = true;
    CHECK_EQ(quirkFromError("HTTP 400: system.0.cache_control.ttl: Extra inputs are not permitted", s), std::string("no_cache_ttl"));
    s.cacheTtl = false;
    CHECK_EQ(quirkFromError("HTTP 422: messages.0.content.0.cache_control: unknown field", s), std::string("no_cache_marks"));
    s.cacheMarks = false;
    CHECK(quirkFromError("HTTP 422: messages.0.content.0.cache_control: unknown field", s).empty());
    return "";
}

TEST(brain_Implicit_Fast_Route_Avoids_Well_Observed_Unhealthy_Or_Slow_Providers) {
    std::string home = makeTempDir("pocket-route-health");
    HomeGuard isolated(home);
    CHECK(brainPreferFast("main", "unknown")); // unknown is not fabricated as bad
    brainNoteHealth("one-failure", false, 100);
    CHECK(brainPreferFast("main", "one-failure")); // one sample is not a trend
    for (int i = 0; i < 8; ++i) {
        brainNoteHealth("main", true, 1000);
        brainNoteHealth("unhealthy", false, 100);
        brainNoteHealth("slow", true, 9000);
        brainNoteHealth("fast", true, 400);
    }
    CHECK(!brainPreferFast("main", "unhealthy"));
    CHECK(!brainPreferFast("main", "slow"));
    CHECK(brainPreferFast("main", "fast"));
    CHECK(brainPreferFast("unknown", "slow")); // no main latency to compare
    CHECK(brainPreferFast("unhealthy", "unhealthy")); // the very same route is never compared with itself
    // Two models behind one provider/gateway are judged separately.
    std::string slowModel = brainRouteKey("gateway", "fast-model"), mainModel = brainRouteKey("gateway", "main-model");
    for (int i = 0; i < 8; ++i) {
        brainNoteHealth(mainModel, true, 1000);
        brainNoteHealth(slowModel, true, 9000);
    }
    CHECK(!brainPreferFast(mainModel, slowModel));
    CHECK(brainPreferFast(mainModel, brainRouteKey("gateway", "untried-model")));  // sparse data stays eligible
    CHECK(brainRouteKey("gateway", "m", "anthropic") != brainRouteKey("gateway", "m"));  // explicit routing is its own route
    rmRf(home);
    return "";
}

TEST(catalog_Parses_OpenRouter_And_Bare_Shapes) {
    auto or_ = parseCatalog("openrouter", R"({"data":[
        {"id":"a/think","context_length":131072,"supported_parameters":["tools","reasoning"],
         "architecture":{"input_modalities":["text","image"]},"pricing":{"prompt":"0.0000003","completion":"0.0000012"}},
        {"id":"a/plain","context_length":8192,"supported_parameters":["tools"]},
        {"id":"text-embedding-3","context_length":8192}]})");
    CHECK(or_.size() == 2);
    CHECK(or_[0].reasoning == 1 && or_[0].vision && std::fabs(or_[0].inPrice - 0.3) < 1e-9);
    CHECK(or_[1].reasoning == 0 && or_[1].context == 8192);
    CHECK(catalogLabel(or_[0]).find("think") != std::string::npos);
    auto bare = parseCatalog("together", R"([{"id":"m1","type":"chat","context_length":32768,"pricing":{"input":0.2,"output":0.6}},{"id":"e","type":"embedding"}])");
    CHECK(bare.size() == 1 && bare[0].outPrice == 0.6 && bare[0].reasoning == -1);
    CHECK(bare[0].cacheReadPrice == -1);
    auto limits = parseCatalog("x", R"([{"id":"router","context_length":200000,"top_provider":{"max_completion_tokens":65536}},
        {"id":"claude","max_input_tokens":1000000,"max_tokens":128000},{"id":"gemini","inputTokenLimit":1048576,"outputTokenLimit":65536},
        {"id":"window","context_length":32768,"max_tokens":32768}])");
    CHECK_EQ(limits.size(), (size_t)4);
    CHECK(limits[0].maxOutput == 65536 && limits[1].maxOutput == 128000 && limits[2].maxOutput == 65536);
    CHECK_EQ(limits[3].maxOutput, -1L);  // here max_tokens is the whole window
    auto cached = parseCatalog("openrouter", R"({"data":[{"id":"a/c","pricing":{"prompt":"0.000003","completion":"0.000015",
        "input_cache_read":"0.0000003","input_cache_write":"0.00000375"}}]})");
    CHECK(cached.size() == 1 && std::fabs(cached[0].cacheReadPrice - 0.3) < 1e-9 && std::fabs(cached[0].cacheWritePrice - 3.75) < 1e-9);
    return "";
}

TEST(catalog_Says_Which_Models_Cannot_Call_Tools) {
    auto c = parseCatalog("openrouter", R"({"data":[{"id":"a/draw","context_length":8192,"supported_parameters":["temperature"]},
        {"id":"a/code","supported_parameters":["temperature","tools"]},{"id":"a/router","supported_parameters":[]},{"id":"a/unsaid"}]})");
    std::vector<std::string> labels;
    for (const auto& m : c) labels.push_back(catalogLabel(m));
    CHECK_EQ(join(labels, "|"), "openrouter:a/draw  8k  no tools|openrouter:a/code|openrouter:a/router|openrouter:a/unsaid");
    const std::string home = makeTempDir("pocket-catalog");
    HomeGuard hg(home);
    CHECK(ensureDir(stateDir(), 0700).ok);
    CHECK(atomicWriteFile(stateDir() + "/catalog.json", R"({"providers":{"openrouter":{"models":[{"id":"a/draw","notools":true}]}}})", 0600).ok);
    CHECK_EQ(catalogLabel(catalogLoad(defaultConfig()).at(0)), "openrouter:a/draw  no tools");
    rmRf(home);
    return "";
}

TEST(catalog_Leaves_Out_What_Only_Takes_Batch_Jobs) {
    auto c = parseCatalog("openrouter", R"({"data":[
        {"id":"a/opus","endpoints":["/api/v1/chat/completions","/api/v1/messages"]},
        {"id":"a/opus:batch","endpoints":["/api/v1/batches"]},
        {"id":"a/both","endpoints":["/api/v1/batches","/api/v1/chat/completions"]},
        {"id":"a/unsaid"},{"id":"a/none","endpoints":[]}]})");
    std::vector<std::string> ids;
    for (const auto& m : c) ids.push_back(m.id);
    CHECK_EQ(join(ids, " "), "a/opus a/both a/unsaid a/none");
    return "";
}

TEST(catalog_Records_Mandatory_Reasoning_Floor) {
    auto c = parseCatalog("openrouter", R"({"data":[
        {"id":"z/must","supported_parameters":["reasoning"],
         "reasoning":{"mandatory":true,"supported_efforts":["max","high","low"],"default_effort":"max"}},
        {"id":"z/opt","supported_parameters":["reasoning"],"reasoning":{"mandatory":false}}]})");
    CHECK(c.size() == 2);
    CHECK_EQ(c[0].floor, std::string("low"));
    CHECK(c[1].floor.empty() && c[1].reasoning == 1);
    return "";
}

TEST(catalog_Fills_In_What_The_Config_Leaves_Open) {
    CatalogModel published;
    published.provider = "gateway";
    published.context = 200000;
    published.inPrice = 2;
    published.outPrice = 10;
    ResolvedModel m;
    m.provider.name = "gateway";
    m.options.outPrice = 9;
    auto applied = [&](const std::string& id) {
        published.id = id;
        ResolvedModel r = m;
        r.model = id;
        catalogApplyFrom(defaultConfig(), {published}, r);
        return r;
    };
    const ResolvedModel plain = applied("some-model");
    CHECK(plain.context == 200000 && plain.options.inPrice == 2 && plain.options.outPrice == 9);
    CHECK(plain.options.cacheReadPrice == -1);
    // What Anthropic charges for cached input, as a share of the input price.
    for (const auto& [id, share] : std::vector<std::pair<std::string, double>>{
             {"claude-haiku-5-5", 0.1}, {"claude-opus-5", 0.1}, {"anthropic/claude-sonnet-4.6", 0.1}, {"claude-sonnet-5-6", 0.05},
             {"anthropic/claude-opus-5.5", 0.05}, {"claude-fable-5", 0.1}, {"claude-fable-5-2", 0.025}, {"claude-mythos-5-1", 0.025}})
        if (std::fabs(applied(id).options.cacheReadPrice - 2 * share) > 1e-9) return "wrong share for " + id;
    published.cacheReadPrice = 0.1;
    published.cacheWritePrice = 2.5;
    CHECK(applied("claude-sonnet-5-6").options.cacheReadPrice == 0.1 && applied("some-model").options.cacheWritePrice == 2.5);
    m.options.cacheTtl = "1h";  // which the published price is not for
    CHECK(applied("some-model").options.cacheWritePrice == -1);
    return "";
}

TEST(config_Env_File_And_Roles) {
    std::string home = makeTempDir("pocket-env");
    HomeGuard hg(home);
    CHECK(ensureDir(userConfigDir(), 0700).ok);
    CHECK(atomicWriteFile(userEnvPath(), "# c\nexport POCKET_T1=abc\nPOCKET_T2='q v'\nbad-name=x\nPATH=/nope\n", 0644).ok);
    CHECK(loadEnvFile(userEnvPath()) == 0);  // group/world readable: refused
    chmod(userEnvPath().c_str(), 0600);
    CHECK(loadEnvFile(userEnvPath()) == 2);
    CHECK(std::string(getenv("POCKET_T1")) == "abc" && std::string(getenv("POCKET_T2")) == "q v");
    CHECK(std::string(getenv("PATH")) != "/nope");  // never overrides the shell
    unsetenv("POCKET_T1");
    unsetenv("POCKET_T2");
    CHECK(saveRole("fast", "deepseek:deepseek-flash").ok);
    CHECK(saveRole("main", "glm").ok);
    auto cfg = loadConfig(home);
    CHECK(cfg.ok && cfg.value.roles["fast"] == "deepseek:deepseek-flash" && cfg.value.defaultModel == "glm");
    CHECK(resolveModel(cfg.value, "codex").ok && resolveModel(cfg.value, "nvidia:x/y").ok);
    rmRf(home);
    return "";
}

TEST(oversee_Parses_Local_Yes_Probability) {
    CHECK(std::fabs(parseYesProbability(R"({"completion_probabilities":[{"top_logprobs":[
        {"token":" yes","logprob":-0.105},{"token":" no","logprob":-2.302},{"token":"\n","logprob":-3}]}]})") - 0.9) < 0.01);
    CHECK(parseYesProbability(R"({"completion_probabilities":[{"probs":[{"tok_str":"No","prob":0.8}]}]})") == 0);
    CHECK(parseYesProbability(R"({"content":"x"})") < 0);
    return "";
}

TEST(oversee_Verify_Command_Follows_Project_Type) {
    std::string d = makeTempDir("pocket-verify");
    CHECK(verifyCommand(d).empty());
    CHECK(atomicWriteFile(d + "/Makefile", "all:\n\ntest:\n\t./t\n").ok);
    CHECK(verifyCommand(d) == "make test");
    CHECK(atomicWriteFile(d + "/Makefile", "test :\n\t./t\n").ok);
    CHECK(verifyCommand(d) == "make test");
    rmRf(d);
    return "";
}

TEST(wisdom_Retrieves_Relevant_Sections) {
    CHECK(wisdomDoctrine().find("top priority") != std::string::npos);
    std::string w = wisdomFor("make the landing page ui elegant, fix fonts and colors", 3000);
    CHECK(w.find("## interface") != std::string::npos || w.find("## brand") != std::string::npos);
    CHECK(w.size() <= 3000);
    return "";
}

TEST(agent_Planning_Brief_Only_For_Substantial_Work) {
    auto brief = [](const std::string& request) {
        auto policy = taskPolicy(request);
        return policy.planningBrief && policy.workspaceWork;
    };
    CHECK(brief("Fine-tune a language model with QLoRA in Google Colab"));
    CHECK(brief("Implement the migration across modules and benchmark correctness"));
    CHECK(!brief("How do I fine-tune a language model with QLoRA?"));
    CHECK(!brief("Please make the project title say Pocket Harness."));
    CHECK(!brief("Write a short poem about rain"));
    return "";
}

TEST(agent_Overseer_Nudges_Announced_Work_Then_Finishes) {
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    opts.autonomy = true;
    int n = 0;
    std::vector<std::string> seen;
    opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
        seen.push_back(req.messages.back().content);
        ChatResponse r;
        r.text = n++ == 0 ? "Now let me run the tests." : "All tests pass.";
        return Result<ChatResponse>::Ok(r);
    };
    Agent a(opts);
    CHECK(a.runTurn("run the suite").empty());
    CHECK(n == 2 && seen[1].find("[overseer]") != std::string::npos);
    CHECK(a.stats().nudges == 1);
    return "";
}

TEST(agent_Goal_Runs_Until_Audit_Says_Done) {
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    int work = 0, audits = 0;
    opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
        ChatResponse r;
        if (req.system.find("planning council") != std::string::npos) r.text = "INTENT: ship";
        else if (req.system.find("audit") != std::string::npos) r.text = ++audits < 2 ? "CONTINUE: tests missing" : "DONE";
        else r.text = "Implemented and verified (" + std::to_string(++work) + ").";
        return Result<ChatResponse>::Ok(r);
    };
    Agent a(opts);
    CHECK(a.runGoal("ship it", 5).empty());
    CHECK(work == 2 && audits == 2 && a.goal() == "ship it");
    CHECK(a.goalStatus() == GoalStatus::Completed);
    return "";
}

TEST(agent_Fallback_Role_Takes_Over_Transient_Failures) {
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    opts.fallback = {resolveModel(defaultConfig(), "deepseek").value};
    opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
        if (req.model.provider.name == "orcarouter") return Result<ChatResponse>::Err("HTTP 503: overloaded");
        ChatResponse r;
        r.text = "ok";
        return Result<ChatResponse>::Ok(r);
    };
    Agent a(opts);
    CHECK(a.runTurn("hi").empty() && a.stats().fallbacks == 1);
    return "";
}

TEST(provider_Codex_Body_And_Stream) {
    ChatRequest req;
    req.model = resolveModel(defaultConfig(), "codex").value;
    req.system = "sys";
    req.thinking = "high";
    req.sessionTag = "tag";
    req.messages = {{"user", "hi", {}, ""}, {"assistant", "", {{"c1", "bash", "{\"command\":\"ls\"}"}}, ""},
                    {"tool", "out", {}, "c1"}};
    req.tools = nativeToolDefs();
    auto b = buildCodexBody(req);
    CHECK(b.at("instructions").asStr() == "sys" && !b.at("store").asBool() && b.at("stream").asBool());
    CHECK(b.at("input").size() == 3 && b.at("input").at((size_t)1).at("type").asStr() == "function_call");
    CHECK(b.at("input").at((size_t)2).at("output").asStr() == "out");
    CHECK(b.at("reasoning").at("effort").asStr() == "high" && b.at("prompt_cache_key").asStr() == "tag");
    req.thinking = "max";  // one level more than it has
    CHECK_EQ(buildCodexBody(req).at("reasoning").at("effort").asStr(), std::string("xhigh"));
    CodexStreamAcc acc;
    for (const char* ev : {R"({"type":"response.output_text.delta","delta":"Hel"})",
                           R"({"type":"response.output_text.delta","delta":"lo"})",
                           R"({"type":"response.output_item.done","item":{"type":"function_call","call_id":"x","name":"read","arguments":"{}"}})",
                           R"({"type":"response.output_item.done","item":{"type":"reasoning","encrypted_content":"E"}})",
                           R"({"type":"response.completed","response":{"usage":{"input_tokens":100,"output_tokens":5,"input_tokens_details":{"cached_tokens":60}}}})"})
        acc.feed(json::parse(ev).value);
    auto r = acc.finish();
    CHECK(acc.done && r.text == "Hello" && r.calls.size() == 1 && r.calls[0].id == "x");
    CHECK(r.cacheHit == 60 && r.cacheMiss == 40 && r.replay.at("items").size() == 1);
    return "";
}

TEST(tui_Pick_Filter_Adds_Fuzzy_After_Substring) {
    std::vector<std::string> labels = {"glm-5.3-flash", "deepseek-flash", "claude"};
    auto f = pickFilter(labels, "flash");
    CHECK(f.size() == 2 && f[0] == 0);
    auto t = pickFilter(labels, "depsek");
    CHECK(!t.empty() && t[0] == 1);
    return "";
}

TEST(agent_Recovers_From_Empty_Reasoning_Only_Replies) {
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    int n = 0;
    opts.thinking = "high";
    std::vector<std::string> levels;
    opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
        levels.push_back(req.thinking);
        if (n++ < 2) return Result<ChatResponse>::Err("empty response from provider");
        ChatResponse r;
        r.text = "done";
        return Result<ChatResponse>::Ok(r);
    };
    Agent a(opts);
    std::string err = a.runTurn("go");
    if (!err.empty()) return "runTurn: " + err + " after " + std::to_string(n);
    CHECK(n == 3 && levels[0] == "high" && levels[1] == "high" && levels[2] == "high");
    CHECK(validateHistory(a.messages()).empty());
    return "";
}

TEST(agent_Output_Cap_Raises_Budget_And_Retries) {
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    std::vector<long> budgets;
    opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
        budgets.push_back(req.maxTokens);
        if (budgets.size() == 1)
            return Result<ChatResponse>::Err("provider output limit reached; increase model max_tokens (no tools executed)");
        ChatResponse r;
        r.text = "done";
        return Result<ChatResponse>::Ok(r);
    };
    Agent a(opts);
    CHECK(a.runTurn("write a big file").empty());
    CHECK(budgets.size() == 2 && budgets[1] == budgets[0] * 2);
    CHECK(validateHistory(a.messages()).empty());
    return "";
}

TEST(agent_Empty_Reply_Recovery_Preserves_Anthropic_Adaptive_Cache_Settings) {
    for (const auto& protocol : {"anthropic", "openai"}) {
        AgentOpts options;
        options.model = resolveModel(defaultConfig(), "glm").value;
        options.model.provider.protocol = protocol;
        options.thinking = "adaptive";
        std::vector<std::string> levels;
        options.request = [&](const ChatRequest& request, const ChatCallbacks&) {
            levels.push_back(request.thinking);
            if (levels.size() == 1) return Result<ChatResponse>::Err("empty response from provider");
            ChatResponse response;
            response.text = "42";
            return Result<ChatResponse>::Ok(response);
        };
        Agent agent(options);
        CHECK(agent.runTurn("What is 6 times 7?").empty());
        CHECK_EQ(levels.size(), (size_t)2);
        if (std::string(protocol) == "anthropic") CHECK_EQ(levels, std::vector<std::string>({"high", "high"}));
        else CHECK_EQ(levels[1], std::string("off"));
    }
    return "";
}

TEST(agent_Output_Cap_Recovery_Respects_Explicit_Max_Tokens) {
    AgentOpts options;
    options.model = resolveModel(defaultConfig(), "glm").value;
    options.maxTokens = 512;
    std::vector<long> budgets;
    options.request = [&](const ChatRequest& request, const ChatCallbacks&) {
        budgets.push_back(request.maxTokens);
        if (budgets.size() == 1) return Result<ChatResponse>::Err("provider output limit reached");
        ChatResponse response;
        response.text = "Done in bounded pieces.";
        return Result<ChatResponse>::Ok(response);
    };
    Agent agent(options);
    CHECK(agent.runTurn("Write a small file").empty());
    CHECK_EQ(budgets, std::vector<long>({512, 512}));
    return "";
}

TEST(agent_Read_Image_Attaches_Pixels_To_Next_Message) {
    std::string ws = makeTempDir("pocket-view");
    CHECK(atomicWriteFile(ws + "/shot.png", std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, 'p')).ok);
    auto auth = authorityInit(ws, {}, {}, false);
    CHECK(auth.ok);
    ToolEnv env;
    env.auth = &auth.value;
    env.workspace = ws;
    AgentOpts opts;
    opts.model = resolveModel(defaultConfig(), "glm").value;
    opts.tools = &env;
    int n = 0;
    size_t imagesSeen = 0;
    opts.request = [&](const ChatRequest& req, const ChatCallbacks&) {
        for (const auto& m : req.messages) imagesSeen = std::max(imagesSeen, m.images.size());
        ChatResponse r;
        if (n++ == 0) r.calls = {{"c1", "read", "{\"path\":\"shot.png\"}"}};
        else r.text = "looks right";
        return Result<ChatResponse>::Ok(r);
    };
    Agent a(opts);
    CHECK(a.runTurn("check the screenshot").empty());
    CHECK(imagesSeen == 1 && env.viewImages.empty());
    CHECK(validateHistory(a.messages()).empty());
    authorityClose(auth.value);
    rmRf(ws);
    return "";
}

TEST(brain_Unseen_Vocabulary_Does_Not_Bias_Stop_Class) {
    std::string text;
    for (int i = 0; i < 30; ++i) text += "unseenwordxyz ";
    auto result = classifyStop(text);
    CHECK(result.kind == StopKind::Done);
    CHECK(std::fabs(result.p - 0.6) < 1e-9);
    return "";
}

TEST(brain_State_Isolated_Across_Homes_And_Merged_Across_Processes) {
    std::string dir = makeTempDir("pocket-brain-isolation");
    {
        HomeGuard hg(dir);
        brainNoteQuirk("first:model", "no_reasoning");
        // The parent has already read state. Children must reload under their
        // write lock instead of writing forked copies of that stale snapshot.
        std::vector<pid_t> children;
        for (int i = 0; i < 4; ++i) {
            pid_t pid = fork();
            CHECK(pid >= 0);
            if (!pid) {
                brainNoteQuirk("child:" + std::to_string(i), "no_stream_usage");
                for (int j = 0; j < 4; ++j) brainNoteHealth("shared", true, 10);
                _exit(0);
            }
            children.push_back(pid);
        }
        for (pid_t pid : children) {
            int status = 0;
            CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        }
        for (int i = 0; i < 4; ++i) CHECK(brainQuirks("child:" + std::to_string(i)).size() == 1);
        auto saved = readFileBounded(stateDir() + "/brain.json", 1 << 20);
        CHECK(saved.ok);
        auto parsed = json::parse(saved.value);
        CHECK(parsed.ok && parsed.value.at("health").at("shared").at("n").asInt() == 16);
        {
            HomeGuard other(dir + "/second");
            CHECK(brainQuirks("first:model").empty());
            brainNoteQuirk("second:model", "no_reasoning");
        }
        CHECK(brainQuirks("first:model").size() == 1);
        CHECK(brainQuirks("second:model").empty());
        brainNoteQuirk("tokens:model", "max_tokens");
        brainNoteQuirk("tokens:model", "max_completion_tokens");
        CHECK(brainQuirks("tokens:model") == std::vector<std::string>{"max_completion_tokens"});
    }
    rmRf(dir);
    return "";
}

TEST(oversee_Parses_Whitespace_Prefix_And_Rejects_Invalid_Probabilities) {
    CHECK(parseYesProbability(R"({"completion_probabilities":[
        {"token":"\n","top_probs":[{"token":"\n","prob":1}]},
        {"token":"yes","probs":[{"tok_str":"yes","prob":0.7},{"tok_str":"no","prob":0.3}]}]})") == 0.7);
    CHECK(parseYesProbability(R"({"completion_probabilities":[{"top_probs":[
        {"token":"yes","prob":-1},{"token":"no","prob":2}]}]})") < 0);
    CHECK(parseYesProbability(R"({"completion_probabilities":[{"token":"<think>"},
        {"token":"yes","probs":[{"tok_str":"yes","prob":1}]}]})") < 0);
    return "";
}

TEST(oversee_Local_Server_Stops_Only_When_Last_Session_Leaves) {
    const char* oldHome = getenv("HOME");
    std::string saved = oldHome ? oldHome : "";
    char tmpl[] = "/tmp/pocket-judge-XXXXXX";
    std::string home = mkdtemp(tmpl);
    // Restores HOME and never leaks the fake server, whichever CHECK fails.
    struct Cleanup {
        std::string home, saved;
        bool hadHome;
        pid_t server = -1;
        ~Cleanup() {
            if (server > 0 && kill(server, SIGKILL) == 0) waitpid(server, nullptr, 0);
            if (hadHome) setenv("HOME", saved.c_str(), 1); else unsetenv("HOME");
            (void)!std::system(("rm -rf " + home).c_str());
        }
    } cleanup{home, saved, oldHome != nullptr};
    setenv("HOME", home.c_str(), 1);
    Config cfg;
    cfg.jev = false;  // stay local: no remote judge, no network
    cfg.localLm.model = home + "/none.gguf";  // configured but absent: never spawns
    cfg.localLm.port = 18999;
    CHECK(ensureDir(stateDir(), 0700).ok);
    // A pocket-started server (by some session) recorded in the pid file.
    pid_t server = fork();
    if (server == 0) {
        execl("/bin/sh", "sh", "-c", "while :; do sleep 1; done", "--port", "18999", (char*)nullptr);
        _exit(127);
    }
    cleanup.server = server;
    std::string pidFile = stateDir() + "/judge-18999.pid";
    CHECK(atomicWriteFile(pidFile, std::to_string(server) + "\n").ok);
    usleep(100000);  // let exec land so /proc/PID/cmdline names the port
    judgeWarm(cfg);  // this session registers as a user
    // Another live session holds its own share of the same server.
    int other = open((stateDir() + "/judge-18999.users").c_str(), O_RDWR | O_CLOEXEC);
    CHECK(other >= 0);
    if (flock(other, LOCK_SH | LOCK_NB) != 0) { close(other); CHECK(false); }
    judgeShutdown();
    CHECK(waitpid(server, nullptr, WNOHANG) == 0);  // still serving the other session
    judgeWarm(cfg);   // a fresh session in this process
    close(other);     // the other session exits
    judgeShutdown();  // last one out stops it
    int status = 0;
    bool stopped = false;
    for (int i = 0; i < 80 && !stopped; ++i) {
        pid_t r = waitpid(server, &status, WNOHANG);  // -1: already reaped by the release
        stopped = r == server || (r < 0 && errno == ECHILD);
        if (!stopped) usleep(25000);
    }
    CHECK(stopped);
    CHECK(access(pidFile.c_str(), F_OK) != 0);
    if (stopped) cleanup.server = -1;
    return "";
}

// Concurrent registration used to race on the shared users-file bookkeeping:
// two judges could both open the file, and the loser overwrote g_usersFd and
// leaked its descriptor. assertNoLeakedUsersFd turns that into a hard check.
static int openFdCount() {
    DIR* d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    while (readdir(d)) ++n;
    closedir(d);
    return n;
}

TEST(oversee_Concurrent_Judge_Warm_Registers_Once_And_Leaks_Nothing) {
    std::string home = makeTempDir("pocket-warm");
    CHECK(!home.empty());
    HomeGuard hg(home);
    Config cfg;
    cfg.jev = false;  // stay local: no remote judge, no network
    cfg.localLm.model = home + "/none.gguf";  // configured but absent: never spawns
    cfg.localLm.port = 18997;
    CHECK(ensureDir(stateDir(), 0700).ok);
    int before = openFdCount();
    CHECK(before >= 0);
    std::vector<std::thread> warmers;
    for (int i = 0; i < 8; ++i) warmers.emplace_back([&] { judgeWarm(cfg); });
    for (auto& t : warmers) t.join();
    judgeShutdown();  // drop the share so the accounting is back to zero
    int after = openFdCount();
    rmRf(home);
    // One users-file descriptor is the most a correct registration can hold.
    CHECK(after <= before + 1);
    return "";
}
