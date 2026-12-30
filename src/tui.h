// PocketHarness - native Linux TUI: termios + ANSI, no frameworks.
// Scrollback-based chat rendering (no alternate screen, no dashboard clutter)
// with a readline-like multiline input, streaming Markdown-ish output, and
// prompt-embedded status (model, thinking, context %).
#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "agent.h"
#include "common.h"
#include "config.h"

namespace pocket {

struct TuiOpts {
    Agent* agent = nullptr;      // not owned
    ToolEnv* tools = nullptr;    // not owned
    Config* cfg = nullptr;       // not owned
    ResolvedModel model;
    std::string thinking = "off";
    std::string workspace;
    std::string sessionId;
    // Idle-only handoff: main validates/reserves the target, then reuses its
    // startup/restore path after the UI has restored terminal ownership.
    std::function<std::string(const std::string&)> prepareResume;
    std::string resumeId;  // set only after prepareResume succeeds
    std::string systemSource;  // "" = built-in base prompt
    bool unsafe = false;
    bool allowNet = false;
};

inline constexpr int kTuiResume = 75;

// Full interactive session. Returns process exit code, or kTuiResume with
// opts.resumeId set after the terminal and callbacks have been restored.
int tuiRun(TuiOpts& opts);

// Plain line-based fallback when stdin/stdout are not TTYs.
int lineRun(TuiOpts& opts);

// Human-driven destructive-command approval. Returns true = allow once.
bool askApprovalCli(const std::string& cmd, const std::string& reason);

// Cheap Markdown-ish line renderer (headers, fences, bullets, `code`).
// Exposed for tests.
std::string renderLine(const std::string& line, bool& inFence);

// Visible terminal columns of a string (ANSI zero-width, tabs = tab stops).
// Exposed for tests.
size_t visibleWidth(const std::string& s);

// For text a person decides on: whatever a terminal would act on, reorder or
// not show at all is spelled out, as \x1b or \u202e. Exposed for tests.
std::string spellOut(const std::string& s);

// Rows a terminal needs for one line: a wide character that does not fit moves
// to the next row whole, a tab never leaves its row. Exposed for tests.
int wrappedRows(const std::string& line, int width);

// Compact counts for the status line: 999, 1k, 12.4k, 200k, 1.5M.
// Exposed for tests.
std::string fmtK(long n);

// Footer status line while a turn runs: an animated braille spinner plus
// elapsed time ("⠋ working 12s · queued 0 · ..."), static "paused" while
// held. Pure in (now,start) for tests; honors POCKET_NO_ANIM with a
// static bullet. activity names the current phase ("thinking", "bash");
// lastEvent > 0 flags a silent stretch ("quiet 20s") so stalls are visible.
// Exposed for tests.
std::string busyLine(int64_t now, int64_t start, size_t queued, bool held,
                     const std::string& hint, const std::string& activity = "working",
                     int64_t lastEvent = 0);

// Picker matching: indices of labels containing filter (case-insensitive;
// empty filter matches all). Exposed for tests.
std::vector<size_t> pickFilter(const std::vector<std::string>& labels,
                               const std::string& filter);

// Byte-truncate without splitting a UTF-8 sequence. Exposed for tests.
std::string cutBytes(const std::string& s, size_t maxB);

// Physical input rows and cursor cell, shared by pinned and inline editors.
// Tabs expand at terminal stops; wrapping never splits a UTF-8 character.
struct TuiInputLayout {
    std::vector<std::string> rows;
    size_t cursorRow = 0, cursorCol = 0;
};
TuiInputLayout layoutTuiInput(const std::vector<std::string>& lines, size_t row,
                             size_t col, const std::string& prompt, size_t width);

}  // namespace pocket
