// PocketHarness tests - terminal line rendering + escape safety.
#include "mini.h"

#include <algorithm>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <set>

#include "../src/tui.h"

using namespace pocket;
using namespace pocket::test;

namespace {
const std::string kCurrentSession = "20260927-030000-current";
const std::string kPreviousSession = "20260927-020000-previous";
const std::string kLockedSession = "20260927-040000-locked";
const std::string kForeignSession = "20260927-050000-other-workspace";
// As much of a terminal as pocket uses: what a person sees, and what has
// scrolled off the top.
struct Screen {
    int rows, cols, bottom, r = 0, c = 0, savedR = 0, savedC = 0;
    bool full = false;  // the cursor waits behind the last column
    std::vector<std::vector<std::string>> cells;
    std::vector<std::string> history;
    size_t fed = 0;
    Screen(int height, int width) : rows(height), cols(width), bottom(height - 1), cells((size_t)height, blank()) {}
    std::vector<std::string> blank() const { return std::vector<std::string>((size_t)cols, " "); }
    static std::string line(const std::vector<std::string>& row) {
        std::string out = join(row, "");
        return out.substr(0, out.find_last_not_of(' ') + 1);
    }
    void down() {
        if (r == bottom) {
            history.push_back(line(cells[0]));
            cells.erase(cells.begin());
            cells.insert(cells.begin() + bottom, blank());
        } else if (r + 1 < rows) ++r;
    }
    void put(const std::string& glyph) {
        const int width = (int)visibleWidth(glyph);
        if (!width) return;
        if (full || c + width > cols) down(), c = 0, full = false;
        for (int i = 0; i < width; ++i) cells[(size_t)r][(size_t)(c + i)] = i ? "" : glyph;
        c += width;
        if (c >= cols) c = cols - 1, full = true;
    }
    void feed(const std::string& s) {
        for (size_t i = fed; i < s.size(); fed = i) {
            const unsigned char b = (unsigned char)s[i];
            if (b != 0x1b) {
                size_t n = b < 0xc0 ? 1 : b < 0xe0 ? 2 : b < 0xf0 ? 3 : 4;
                if (i + n > s.size()) return;
                if (b == '\n') down(), full = false;
                else if (b == '\r') c = 0, full = false;
                else if (b >= 0x20) put(s.substr(i, n));
                i += n;
                continue;
            }
            if (i + 1 >= s.size()) return;
            if (s[i + 1] != '[') {
                if (s[i + 1] == '7') savedR = r, savedC = c;
                if (s[i + 1] == '8') r = std::min(savedR, rows - 1), c = std::min(savedC, cols - 1), full = false;
                i += 2;
                continue;
            }
            size_t end = i + 2;
            while (end < s.size() && !(s[end] >= 0x40 && s[end] <= 0x7e)) ++end;
            if (end >= s.size()) return;
            const std::string args = s.substr(i + 2, end - i - 2);
            const size_t semi = args.find(';');
            const int first = atoi(args.c_str()), second = semi == std::string::npos ? 0 : atoi(args.c_str() + semi + 1);
            auto erase = [&](int row, int from) { for (int x = from; x < cols; ++x) cells[(size_t)row][(size_t)x] = " "; };
            switch (s[end]) {
                case 'A': r = std::max(0, r - std::max(1, first)); break;
                case 'B': r = std::min(rows - 1, r + std::max(1, first)); break;
                case 'C': c = std::min(cols - 1, c + std::max(1, first)); break;
                case 'H': r = std::clamp(first, 1, rows) - 1; c = std::clamp(second, 1, cols) - 1; break;
                case 'J': erase(r, first == 2 ? 0 : c); for (int y = first == 2 ? 0 : r + 1; y < rows; ++y) erase(y, 0); break;
                case 'K': erase(r, c); break;
                case 'r': bottom = (second ? std::min(second, rows) : rows) - 1; r = c = 0; break;
            }
            if (s[end] != 'm' && s[end] != 'K') full = false;
            i = end + 1;
        }
    }
    // A window that shrinks pushes what is above the cursor into the history.
    void resize(int height, int width) {
        while (r >= height) { history.push_back(line(cells[0])); cells.erase(cells.begin()); --r; --savedR; }
        rows = height; cols = width; bottom = rows - 1;
        cells.resize((size_t)rows, blank());
        for (auto& row : cells) row.resize((size_t)cols, " ");
    }
    std::string text() const {
        std::string out = join(history, "\n");
        for (const auto& row : cells) out += "\n" + line(row);
        return out;
    }
};

// A real PTY exercises terminal ownership and raw-mode input without network
// requests or a terminal framework. A pipe holds the first mock response open.
struct TuiFixture {
    std::string home = makeTempDir("pocket-tui");
    int master = -1, release = -1;
    pid_t child = -1;
    std::string output;
    bool plain = false;
    explicit TuiFixture(int width = 80, int height = 24, bool lineMode = false, bool pausedGoal = false,
                        bool sessionMode = false, bool attachedImage = false, bool heldAudit = false, bool animate = false) : plain(lineMode) {
        master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (master < 0 || grantpt(master) || unlockpt(master)) return;
        char* path = ptsname(master);
        if (!path) return;
        int slave = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
        int gate[2];
        if (slave < 0 || pipe2(gate, O_CLOEXEC)) {
            if (slave >= 0) close(slave);
            return;
        }
        winsize size{};
        size.ws_col = (unsigned short)width;
        size.ws_row = (unsigned short)height;
        ioctl(slave, TIOCSWINSZ, &size);
        std::cout.flush();
        std::cerr.flush();
        child = fork();
        if (child == 0) {
            close(master);
            close(gate[1]);
            setsid();
            ioctl(slave, TIOCSCTTY, 0);
            dup2(slave, STDIN_FILENO);
            dup2(slave, STDOUT_FILENO);
            dup2(slave, STDERR_FILENO);
            close(slave);
            setenv("HOME", home.c_str(), 1);
            setenv("XDG_CONFIG_HOME", (home + "/config").c_str(), 1);
            setenv("XDG_STATE_HOME", (home + "/state").c_str(), 1);
            if (animate) unsetenv("POCKET_NO_ANIM");
            else setenv("POCKET_NO_ANIM", "1", 1);
            setenv("NO_COLOR", "1", 1);
            setenv("TERM", "xterm", 1);
            Config cfg = defaultConfig();
            ToolEnv env;
            env.workspace = home;
            AgentOpts ao;
            ao.model = resolveModel(cfg, "glm").value;
            ao.tools = &env;
            int currentLease = -1, lockedLease = -1, targetLease = -1;
            if (sessionMode) {
                ensureDir(sessionDir(), 0700);
                for (const auto& id : {kCurrentSession, kPreviousSession, kLockedSession, kForeignSession}) {
                    atomicWriteFile(sessionDir() + "/" + id + ".jsonl", "", 0600);
                    SessionMeta meta;
                    meta.workspace = id == kForeignSession ? home + "/elsewhere" : home;
                    meta.modelSpec = ao.model.spec;
                    sessionSaveMeta(id, meta);
                    if (id != kCurrentSession) {
                        sessionAppend(id, {"user", "old question for " + id, "", "", "", true});
                        sessionAppend(id, {"assistant", "old answer", "", "", "", true});
                    }
                }
                currentLease = sessionLock(kCurrentSession).value;
                lockedLease = sessionLock(kLockedSession).value;
                ao.sessionId = env.sessionId = kCurrentSession;
            }
            bool holdGoalWork = false;
            ao.request = [&](const ChatRequest& req, const ChatCallbacks& cb) -> Result<ChatResponse> {
                const ChatMessage* latest = &req.messages.back();
                for (auto it = req.messages.rbegin(); it != req.messages.rend(); ++it)
                    if (it->role == "user" && !startsWith(it->content, "[workspace activity")) { latest = &*it; break; }
                std::string user = latest->content;
                if (user == "image check" && cb.onToken)
                    cb.onToken("IMAGE_COUNT:" + std::to_string(latest->images.size()) + "\n");
                if (req.system.find("You are the planning council") != std::string::npos)
                    holdGoalWork = user.find("REQUEST:\nhold") != std::string::npos;
                bool heldGoal = req.stream && holdGoalWork && user.find("[goal") != std::string::npos;
                if (heldGoal) holdGoalWork = false;
                bool auditGate = heldAudit && req.system.find("You audit an autonomous agent") != std::string::npos;
                if (user == "first" || user == "quiet thinking" || user == "delayed approval" || user == "viewportstream" || heldGoal || auditGate) {
                    if (env.onEvent) env.onEvent("judge: local LM ran successfully (fixture)");
                    if (auditGate && env.onEvent) env.onEvent("AUDIT_READY");
                    if (user == "quiet thinking" && cb.onReasoning) cb.onReasoning("THINKING_RUNNING\n");
                    else if (!auditGate && cb.onToken) cb.onToken(user == "viewportstream" ? std::string(600, 'z') + "TAIL_READY" :
                                              heldGoal ? "GOAL_RUNNING\n" : "FIRST_RUNNING\n");
                    for (;;) {
                        if (cb.cancel && cb.cancel->load()) return Result<ChatResponse>::Err("cancelled");
                        pollfd ready{gate[0], POLLIN, 0};
                        if (poll(&ready, 1, 20) > 0) {
                            char go;
                            if (read(gate[0], &go, 1) == 1) break;
                        }
                    }
                }
                if (user == "approval" || user == "delayed approval") user = env.askApproval("fixture command", "fixture reason") ? "allowed" : "denied";
                if (user == "approval then work") {
                    user = env.askApproval("fixture command", "fixture reason") ? "allowed" : "denied";
                    for (char go; read(gate[0], &go, 1) != 1;) {}  // until finishFirst()
                }
                if (user == "oversized approval")
                    user = env.askApproval(std::string(65537, 'x'), "fixture reason") ? "unexpected allowance" : "oversized rejected";
                if (user == "hidden approval")
                    user = env.askApproval("ls #\033]\ntrue || rm -rf x #\a \xc2\x9b" "2K \xe2\x80\xae", "fixture reason") ? "allowed" : "denied";
                if (user == "open fence" && cb.onReasoning && cb.onToken) {
                    cb.onReasoning("let me see\n```\nint x;");
                    cb.onToken("plain **bold**\n");
                }
                if (user == "cancel" || user == "late approval") {
                    if (cb.onToken) cb.onToken("CANCEL_RUNNING\n");
                    for (int i = 0; i < 200 && cb.cancel && !cb.cancel->load(); ++i)
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    if (user == "late approval") env.askApproval("raced command", "after cancellation");
                    if (cb.cancel && cb.cancel->load()) return Result<ChatResponse>::Err("cancelled");
                }
                if (user == "longstream" && cb.onToken) {
                    for (int i = 0; i < 40; ++i) cb.onToken(std::string(80, 'z'));
                    cb.onToken("\nLONG_DONE\n");
                }
                ChatResponse reply;
                reply.text = req.system.find("You audit an autonomous agent") != std::string::npos ? "DONE" : "REPLY:" + json::stringify(user) + "\n";
                if (cb.onToken) cb.onToken(reply.text);
                return Result<ChatResponse>::Ok(reply);
            };
            Agent agent(ao);
            if (attachedImage) {
                std::string imagePath = home + "/pending.png";
                atomicWriteFile(imagePath, std::string("\x89PNG\r\n\x1a\nPAYLOAD", 15), 0600);
                if (!agent.attachImage(imagePath).empty()) _exit(94);
            }
            if (pausedGoal) {
                std::atomic<bool> stopped{true};
                agent.setCancel(&stopped);
                agent.runGoal("seeded goal");
                agent.setCancel(nullptr);
            }
            TuiOpts opts;
            opts.agent = &agent;
            opts.tools = &env;
            opts.cfg = &cfg;
            opts.model = ao.model;
            opts.workspace = home;
            opts.sessionId = ao.sessionId;
            if (sessionMode) opts.prepareResume = [&](const std::string& id) {
                auto resolved = sessionResolve(id, home);
                if (!resolved.ok) return resolved.error;
                auto lease = sessionLock(id);
                if (!lease.ok) return lease.error;
                targetLease = lease.value;
                return std::string();
            };
            int rc;
            for (;;) {
                rc = plain ? lineRun(opts) : tuiRun(opts);
                if (env.cancel || env.onEvent || env.onToolDone || env.askApproval) { rc = 91; break; }
                if (rc != kTuiResume) break;
                if (targetLease < 0) { rc = 92; break; }
                close(currentLease);
                currentLease = targetLease;
                targetLease = -1;
                ao.sessionId = env.sessionId = opts.sessionId = opts.resumeId;
                agent = Agent(ao);
                if (!agent.restore(opts.sessionId).ok) { rc = 93; break; }
            }
            if (currentLease >= 0) close(currentLease);
            if (lockedLease >= 0) close(lockedLease);
            if (targetLease >= 0) close(targetLease);
            _exit(rc);
        }
        close(slave);
        close(gate[0]);
        release = gate[1];
    }
    bool send(const std::string& bytes) {
        size_t off = 0;
        while (off < bytes.size()) {
            ssize_t n = write(master, bytes.data() + off, bytes.size() - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            off += (size_t)n;
        }
        return true;
    }
    bool sendDraining(const std::string& bytes) {
        int flags = fcntl(master, F_GETFL);
        if (flags < 0 || fcntl(master, F_SETFL, flags | O_NONBLOCK)) return false;
        size_t off = 0;
        int64_t until = nowMs() + 5000;
        while (off < bytes.size() && nowMs() < until) {
            pollfd p{master, POLLIN | POLLOUT, 0};
            if (poll(&p, 1, 30) <= 0) continue;
            if (p.revents & POLLIN) {
                char buffer[8192];
                ssize_t n = read(master, buffer, sizeof buffer);
                if (n > 0) output.append(buffer, (size_t)n);
            }
            if (p.revents & POLLOUT) {
                ssize_t n = write(master, bytes.data() + off, bytes.size() - off);
                if (n > 0) off += (size_t)n;
                else if (errno != EAGAIN && errno != EINTR) break;
            }
        }
        int restored = fcntl(master, F_SETFL, flags);
        return off == bytes.size() && restored == 0;
    }
    bool waitFor(const std::string& text, int timeout = 3000) {
        int64_t until = nowMs() + timeout;
        while (output.find(text) == std::string::npos && nowMs() < until) {
            pollfd p{master, POLLIN, 0};
            if (poll(&p, 1, 30) <= 0) continue;
            char b[8192];
            ssize_t n = read(master, b, sizeof b);
            if (n <= 0) return false;
            output.append(b, (size_t)n);
        }
        return output.find(text) != std::string::npos;
    }
    bool ready() { return child > 0 && waitFor(plain ? "pocket " : "cache "); }
    void finishFirst() { char c = 'x'; if (write(release, &c, 1) != 1) return; }
    bool quit() {
        if (!send("/quit\r")) return false;
        int status = 0;
        int64_t until = nowMs() + 3000;
        while (nowMs() < until) {
            pid_t r = waitpid(child, &status, WNOHANG);
            if (r == child) {
                child = -1;
                termios term{};
                return WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
                       tcgetattr(master, &term) == 0 && (term.c_lflag & ECHO) && (term.c_lflag & ICANON);
            }
            pollfd p{master, POLLIN, 0};
            if (poll(&p, 1, 20) > 0) {
                char b[8192];
                ssize_t n = read(master, b, sizeof b);
                if (n > 0) output.append(b, (size_t)n);
            }
        }
        return false;
    }
    ~TuiFixture() {
        if (child > 0) {
            kill(child, SIGKILL);
            while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
        }
        if (release >= 0) close(release);
        if (master >= 0) close(master);
        rmRf(home);
    }
};
}  // namespace

TEST(tui_Reminders_Register_List_Clear_Without_Starting_A_Turn) {
    for (bool lineMode : {false, true}) {
        TuiFixture fixture(80, 24, lineMode);
        CHECK(fixture.ready());
        CHECK(fixture.send("/reminder Preserve API compatibility.\r"));
        CHECK(fixture.waitFor("reminder saved; repeats every 5 min during active work"));
        CHECK(fixture.send("/reminder list\r"));
        CHECK(fixture.waitFor("1) Preserve API compatibility."));
        CHECK(fixture.output.find("REPLY:") == std::string::npos);
        CHECK(fixture.send("Hello\r"));
        CHECK(fixture.waitFor("REPLY:\"Hello\""));
        CHECK(fixture.send("/reminder clear\r"));
        CHECK(fixture.waitFor("reminders cleared"));
        CHECK(fixture.quit());
    }
    return "";
}

TEST(tui_Followup_Typed_During_Response) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.waitFor("provider orcarouter"));
    CHECK(t.waitFor("model z-ai/glm-5.3-flash"));
    CHECK(t.waitFor("thinking off"));
    CHECK(t.waitFor("total unreported"));
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.waitFor("judge: local LM ran successfully"));
    CHECK(t.send("seconx\177d"));
    CHECK(t.waitFor("> second"));  // visible/editable before the provider finishes
    CHECK(t.send("\rthird\r"));
    CHECK(t.waitFor("queued 2"));
    t.finishFirst();
    CHECK(t.waitFor("REPLY:\"second\""));
    CHECK(t.waitFor("REPLY:\"third\""));
    CHECK(t.output.find("REPLY:\"second\"") < t.output.find("REPLY:\"third\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Multibyte_Split_Across_Writes_Is_Not_Split_Again) {
    TuiFixture t;
    CHECK(t.ready());
    // A multi-byte character split across two writes used to reach the editor
    // as a lone lead byte, so a cursor command in the next read landed inside
    // the sequence and corrupted it.
    CHECK(t.send("\xc3"));
    CHECK(t.send("\xa9ok\r"));
    CHECK(t.waitFor("REPLY:\"\xc3\xa9ok\""));
    // The 3-byte and 4-byte forms must survive the same split.
    CHECK(t.send("\xe2"));
    CHECK(t.send("\x82\xacok\r"));
    CHECK(t.waitFor("REPLY:\"\xe2\x82\xacok\""));
    CHECK(t.send("\xf0\x9f"));
    CHECK(t.send("\x98\x80ok\r"));
    CHECK(t.waitFor("REPLY:\"\xf0\x9f\x98\x80ok\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Paste_Multiline_And_Command_Boundary) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("\033[200~one\r\ntwo\033[201~\r"));
    CHECK(t.waitFor("REPLY:\"one\\ntwo\""));
    CHECK(t.send("/goalkeeper\r"));
    CHECK(t.waitFor("unknown command /goalkeeper"));
    CHECK(t.send("/thinking\thigh\r/session\r"));
    CHECK(t.waitFor("thinking: high"));
    CHECK(t.waitFor("messages:"));
    CHECK(t.send("\033[200~é\nx\033[201~\033[AQ\r"));
    CHECK(t.waitFor("REPLY:\"Qé\\nx\""));
    CHECK(t.send(std::string("\xc3", 1) + "\001\033[CX\r"));
    CHECK(t.waitFor("REPLY:" + json::stringify(std::string("\xc3", 1) + "X")));
    CHECK(t.quit());
    return "";
}

TEST(tui_Escape_Holds_Queue_And_Preserves_Draft) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.send("older\rkept draft"));
    CHECK(t.waitFor("queued 1"));
    CHECK(t.waitFor("> kept draft"));
    CHECK(t.send("\033"));
    CHECK(t.waitFor("(paused;"));
    CHECK(!t.waitFor("REPLY:\"older\"", 150));
    // A status command must not release held prompts. Retain the draft by
    // using history after the command, as a user can do with Ctrl-P.
    CHECK(t.send("\025/session\r"));
    CHECK(t.waitFor("messages:"));
    CHECK(!t.waitFor("REPLY:\"older\"", 100));
    CHECK(t.send("kept draft"));
    CHECK(t.send(" continued\r"));
    CHECK(t.waitFor("REPLY:\"older\""));
    CHECK(t.waitFor("REPLY:\"kept draft continued\""));
    CHECK(t.output.find("REPLY:\"older\"") < t.output.find("REPLY:\"kept draft continued\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Footer_Follows_Commands_Without_Reading_A_Live_Turn) {
    TuiFixture t;
    CHECK(t.ready());
    // Assert on the footer only: the echoed input also contains "thinking high",
    // so that substring proves nothing. The footer renders "· thinking high"
    // with no colon; /session prints "· thinking: high".
    CHECK(t.waitFor("· thinking off"));
    // The footer renders a cached snapshot rather than reading the live agent,
    // so a command that changes what it displays must republish it.
    CHECK(t.send("/thinking high\r"));
    CHECK(t.waitFor("thinking: high"));
    CHECK(t.waitFor("· thinking high"));
    // ...and the turn thread must keep refreshing it during work.
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.waitFor("· thinking high"));
    CHECK(t.waitFor("ctx "));
    t.finishFirst();
    CHECK(t.waitFor("REPLY:\"first\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Working_Footer_Shows_Liveness_And_Elapsed) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.waitFor("working · queued 0"));  // static bullet under POCKET_NO_ANIM
    CHECK(t.waitFor("writing 1s", 4000));    // phase + elapsed tick while gated
    t.finishFirst();
    CHECK(t.waitFor("REPLY:\"first\""));
    CHECK(t.waitFor("done in"));
    CHECK(t.quit());
    return "";
}

// Sample fresh PTY paints, not historical status text. NO_COLOR remains set
// to prove that disabling color does not disable the liveness animation.
static std::set<std::string> sampleBusyFrames(TuiFixture& t, const std::string& phase) {
    t.output.clear();
    (void)t.waitFor("NEVER_A_REAL_TUI_EVENT", 520);
    std::set<std::string> frames;
    for (const char* glyph : {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"})
        if (t.output.find(std::string(glyph) + " " + phase) != std::string::npos) frames.insert(glyph);
    return frames;
}

TEST(tui_Thinking_Animation_Remains_Visible_Through_Resize_And_Recovery) {
    TuiFixture t(80, 24, false, false, true, false, false, true);
    CHECK(t.ready() && t.send("quiet thinking\r") && t.waitFor("THINKING_RUNNING"));
    CHECK(sampleBusyFrames(t, "thinking").size() >= 3);
    winsize size{}; size.ws_col = 20; size.ws_row = 12;
    CHECK(ioctl(t.master, TIOCSWINSZ, &size) == 0 && kill(t.child, SIGWINCH) == 0);
    CHECK(sampleBusyFrames(t, "thinking").size() >= 3);
    size.ws_row = 5;
    CHECK(ioctl(t.master, TIOCSWINSZ, &size) == 0 && kill(t.child, SIGWINCH) == 0);
    (void)sampleBusyFrames(t, "thinking");
    size.ws_col = 80; size.ws_row = 24;
    CHECK(ioctl(t.master, TIOCSWINSZ, &size) == 0 && kill(t.child, SIGWINCH) == 0);
    CHECK(sampleBusyFrames(t, "thinking").size() >= 3);
    CHECK(t.send("draft survives") && t.waitFor("> draft survives"));
    CHECK(sampleBusyFrames(t, "thinking").size() >= 3);
    CHECK(t.output.find("draft survives") == std::string::npos); // ticks repaint only the activity row
    CHECK(t.send("\033") && t.waitFor("(paused;"));
    CHECK(sampleBusyFrames(t, "thinking").empty());
    CHECK(t.send(" continued\r") && t.waitFor("REPLY:\"draft survives continued\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Active_Goal_Animates_While_The_Followup_Queue_Is_Held) {
    TuiFixture t(80, 24, false, false, false, false, false, true);
    CHECK(t.ready() && t.send("first\r") && t.waitFor("FIRST_RUNNING"));
    CHECK(t.send("older\r") && t.waitFor("queued 1"));
    CHECK(t.send("\033") && t.waitFor("(paused;"));
    CHECK(t.send("/goal hold\r") && t.waitFor("GOAL_RUNNING"));
    CHECK(sampleBusyFrames(t, "writing").size() >= 3);
    CHECK(t.output.find("paused · queued 1") == std::string::npos);
    CHECK(t.send("\033") && t.waitFor("(paused;"));
    CHECK(t.send("/queue\r") && t.waitFor("queue: 1 held"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Double_Toggle_Status_And_Usage) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("/double\r"));
    CHECK(t.waitFor("Double mode: ON"));
    CHECK(t.waitFor("2× "));
    CHECK(t.send("/double status\r"));
    CHECK(t.waitFor("Double mode: ON"));
    CHECK(t.send("/session\r"));
    CHECK(t.waitFor("double: ON (2×)"));
    CHECK(t.send("/double off\r"));
    CHECK(t.waitFor("Double mode: OFF"));
    CHECK(t.send("/double bogus\r"));
    CHECK(t.waitFor("usage: /double"));
    CHECK(t.send("/double\r"));
    CHECK(t.waitFor("Double mode: ON"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Double_Turn_Shows_States_And_Unified_Reply) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("/double\r"));
    CHECK(t.waitFor("Double mode: ON"));
    CHECK(t.send("hi\r"));
    CHECK(t.waitFor("◆ pocket 2×"));
    CHECK(t.waitFor("Double: 2×"));
    CHECK(t.waitFor("Double A + B ready"));
    CHECK(t.waitFor("reconciling into one plan"));
    CHECK(t.waitFor("REPLY:"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Cancelled_Turn_Does_Not_Hold_Next_Goal_Turn) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.send("\033"));
    CHECK(t.waitFor("(paused;"));
    size_t mark = t.output.size();
    // A /goal turn (unlike plain input) does not pass the idle-loop release,
    // so a stale hold would mislabel its whole footer "paused".
    CHECK(t.send("/goal hold\r"));
    CHECK(t.waitFor("GOAL_RUNNING"));
    std::string tail = t.output.substr(mark);
    CHECK(tail.find("working · queued 0") != std::string::npos);
    CHECK(tail.find("paused") == std::string::npos);
    t.finishFirst();
    CHECK(t.waitFor("goal met"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Busy_Paste_Decoder_Survives_Turn_End) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.send("\033[200~café\nsecond"));
    CHECK(t.waitFor("... second"));
    t.finishFirst();
    CHECK(t.waitFor("REPLY:\"first\""));
    CHECK(t.send(" line\033[201~\033[A\001X\r"));
    CHECK(t.waitFor("REPLY:\"Xcafé\\nsecond line\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Queue_Limit_Retains_Draft_And_Controls_Held_Work) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    std::string many;
    for (int i = 0; i < 64; ++i) many += "queued-" + std::to_string(i) + "\r";
    CHECK(t.send(many + "overflow retained\r"));
    CHECK(t.waitFor("queued 64"));
    CHECK(t.waitFor("queue full"));
    CHECK(t.waitFor("> overflow retained"));
    CHECK(t.send("\033"));
    CHECK(t.waitFor("(paused;"));
    CHECK(t.send("\r\025/queue status\r"));  // same capacity guard also applies while idle
    CHECK(t.waitFor("queue: 64 held"));
    CHECK(t.output.find("REPLY:\"queued-0\"") == std::string::npos);
    CHECK(t.send("/queue clear\r/queue resume\r"));
    CHECK(t.waitFor("queue: 0 ready"));
    CHECK(t.send("after clearing\r"));
    CHECK(t.waitFor("REPLY:\"after clearing\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Queued_Yes_Does_Not_Approve) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("delayed approval\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.send("yes do X\rretained draft"));
    CHECK(t.waitFor("queued 1"));
    CHECK(t.waitFor("> retained draft"));
    t.finishFirst();
    CHECK(t.waitFor("Allow once? [y/N]"));
    CHECK(!t.waitFor("allowed once", 750));
    CHECK(t.send("n"));
    CHECK(t.waitFor("REPLY:\"denied\""));
    CHECK(t.waitFor("REPLY:\"yes do X\""));
    CHECK(t.send(" done\r"));
    CHECK(t.waitFor("REPLY:\"retained draft done\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Goal_Controls_While_Busy) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("/goal hold\r"));
    if (!t.waitFor("GOAL_RUNNING")) return "goal start output: " + sanitizeTerminal(t.output);
    CHECK(t.waitFor("goal active"));
    CHECK(t.send("/goal pause\r"));
    CHECK(t.waitFor("goal pause requested"));
    CHECK(t.waitFor("(paused;"));
    CHECK(t.send("/goal status\r"));
    CHECK(t.waitFor("goal: paused"));
    CHECK(t.waitFor("goal paused"));
    CHECK(t.send("/goal resume\r"));
    CHECK(t.waitFor("goal met"));
    CHECK(t.send("/goal status\r"));
    if (!t.waitFor("goal: completed")) return "goal status after completion notice: " + sanitizeTerminal(t.output);
    CHECK(t.waitFor("goal completed"));
    t.output.clear();
    CHECK(t.send("/goal hold\r"));
    if (!t.waitFor("GOAL_RUNNING")) return "goal restart output: " + sanitizeTerminal(t.output);
    CHECK(t.send("/goal clear\r"));
    CHECK(t.waitFor("goal clear requested"));
    CHECK(t.waitFor("(paused;"));
    CHECK(t.send("/goal status\r"));
    CHECK(t.waitFor("goal: none"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Goal_Completion_Notice_Follows_Saved_State) {
    TuiFixture t(80, 24, false, false, true, false, true);
    CHECK(t.ready());
    CHECK(t.send("/goal finish once\r"));
    CHECK(t.waitFor("AUDIT_READY"));
    struct TranscriptLock {
        int fd = -1;
        ~TranscriptLock() { if (fd >= 0) close(fd); }
    } transcript;
    transcript.fd = open((t.home + "/.local/share/pocketharness/sessions/" + kCurrentSession + ".jsonl").c_str(), O_RDWR | O_CLOEXEC);
    CHECK(transcript.fd >= 0);
    CHECK(flock(transcript.fd, LOCK_EX) == 0);
    t.finishFirst();
    CHECK(t.send("/goal status\r"));
    CHECK(t.waitFor("goal: active"));  // UI still pumps while final persistence is held
    CHECK(!t.waitFor("goal met", 150));
    CHECK(flock(transcript.fd, LOCK_UN) == 0);
    CHECK(t.waitFor("goal met"));
    CHECK(t.send("/goal status\r"));
    if (!t.waitFor("goal: completed")) return "goal status after committed completion: " + sanitizeTerminal(t.output);
    CHECK(t.quit());
    return "";
}

TEST(tui_Line_Mode_Goal_Controls) {
    TuiFixture t(80, 24, true);
    CHECK(t.ready());
    CHECK(t.send("/goal status\n/goal pause\n/goal clear\n/goal resume\n"));
    CHECK(t.waitFor("goal: none"));
    CHECK(t.waitFor("no paused goal to resume"));
    CHECK(t.output.find("REPLY:") == std::string::npos);
    CHECK(t.quit());
    return "";
}

TEST(tui_Oversized_Approval_Cannot_Approve_A_Truncated_Command) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("oversized approval\r"));
    CHECK(t.waitFor("approval text exceeds the 64 KiB display limit"));
    CHECK(t.waitFor("REPLY:\"oversized rejected\""));
    CHECK(t.output.find("Allow once?") == std::string::npos);
    CHECK(t.send("still responsive\r"));
    CHECK(t.waitFor("REPLY:\"still responsive\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Goal_Yields_To_Queued_Followup) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("/goal hold\r"));
    CHECK(t.waitFor("GOAL_RUNNING"));
    CHECK(t.send("change plan\r"));
    CHECK(t.waitFor("queued 1"));
    t.finishFirst();
    CHECK(t.waitFor("USER FOLLOW-UP:\\nchange plan"));
    CHECK(t.waitFor("goal met"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Approval_Posted_After_Cancel_Does_Not_Claim_Input) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("late approval\r"));
    CHECK(t.waitFor("CANCEL_RUNNING"));
    CHECK(t.send("\033"));
    CHECK(t.waitFor("(paused;"));
    CHECK(!t.waitFor("Allow once?", 100));
    CHECK(t.send("still editable\r"));
    CHECK(t.waitFor("REPLY:\"still editable\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Paused_Goal_Explicit_Followup_Resumes) {
    for (bool lineMode : {false, true}) {
        TuiFixture t(80, 24, lineMode, true);
        CHECK(t.ready());
        CHECK(t.send(lineMode ? "resume me\n" : "resume me\r"));
        CHECK(t.waitFor("USER FOLLOW-UP:\\nresume me"));
        CHECK(t.waitFor("goal met"));
        CHECK(t.send(lineMode ? "/goal status\n" : "/goal status\r"));
        CHECK(t.waitFor("goal: completed"));
        CHECK(t.quit());
    }
    return "";
}

TEST(tui_Large_Draft_Resize_Cancel_And_Compact) {
    TuiFixture t(40, 12);
    CHECK(t.ready());
    std::string text(2000, 'x');
    CHECK(t.send("\033[200~" + text + "\033[201~"));
    CHECK(t.send("\033[H\003"));  // clear a long draft while cursor is at its start
    CHECK(t.send("next\r"));
    CHECK(t.waitFor("REPLY:\"next\""));
    CHECK(t.send("a\rb\rc\rd\re\rf\r/compact\r"));
    CHECK(t.waitFor("compacted."));
    CHECK(t.send("after compact\r"));
    CHECK(t.waitFor("REPLY:\"after compact\""));
    winsize small{};
    small.ws_col = 24;
    small.ws_row = 8;
    CHECK(ioctl(t.master, TIOCSWINSZ, &small) == 0);
    CHECK(kill(t.child, SIGWINCH) == 0);
    CHECK(t.send("\014after resize\r"));
    CHECK(t.waitFor("REPLY:\"after resize\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Approval_Cancel_And_Picker_Typeahead) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("approval\r"));
    CHECK(t.waitFor("Allow once? [y/N]"));
    CHECK(t.send("n"));
    CHECK(t.waitFor("REPLY:\"denied\""));
    CHECK(t.send("cancel\r"));
    CHECK(t.waitFor("CANCEL_RUNNING"));
    CHECK(t.send("\003after cancel\r"));
    CHECK(t.waitFor("(stopped;"));
    CHECK(t.waitFor("REPLY:\"after cancel\""));
    // Selection and navigation in a single read must retain the arrow move.
    CHECK(t.send("/thinking\r\033[B\033[B\r"));
    CHECK(t.waitFor("thinking: none"));
    CHECK(t.send("/models\r"));
    CHECK(t.waitFor("subagent"));
    CHECK(t.send("\003/models subagent glm\r"));
    CHECK(t.waitFor("subagent: glm (saved)"));
    CHECK(t.send("/models review glm,glm\r"));
    CHECK(t.waitFor("review: glm,glm (saved)"));
    CHECK(t.send("/models fast glm,glm\r"));
    CHECK(t.waitFor("only the review council accepts multiple"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Stray_Keys_At_An_Approval_Are_A_Draft) {
    TuiFixture t;
    CHECK(t.ready());
    // Someone was typing when the question came up. Not one of these is an
    // answer, nor may it stop pocket from listening.
    for (const char* keys : {"x", "by", "\xc3\xa9", "\033[A", "\033[200~yes\r/thinking high\r\033[201~"}) {
        t.output.clear();
        CHECK(t.send("approval\r"));
        CHECK(t.waitFor("Allow once? [y/N]"));
        t.output.clear();
        CHECK(t.send(keys));
        CHECK(!t.waitFor("REPLY:", 300));
        CHECK(t.output.find("allowed once") == std::string::npos && t.output.find("rejected") == std::string::npos);
        CHECK(t.waitFor("Allow once? [y/N]"));  // asked again once the typing stops
        CHECK(!t.waitFor("REPLY:", 750));
        CHECK(t.send("y\r"));                   // Enter out of habit does not send the draft
        CHECK(t.waitFor("REPLY:\"allowed\""));
        CHECK(t.waitFor("done in"));
        CHECK(!t.waitFor("REPLY:\"x", 60));
        CHECK(t.send("\003"));  // drop the draft
    }
    CHECK(t.output.find("thinking: high") == std::string::npos);
    // An answer written out in full leaves nothing behind.
    for (const char* word : {"yes", "no"}) {
        t.output.clear();
        CHECK(t.send("approval then work\r"));
        CHECK(t.waitFor("Allow once? [y/N]"));
        for (const char* key = word; *key; ++key) CHECK(t.send(std::string(1, *key)) && !t.waitFor("REPLY:", 40));
        CHECK(!t.waitFor("REPLY:", 700));
        t.finishFirst();
        CHECK(t.waitFor(word == std::string("yes") ? "REPLY:\"allowed\"" : "REPLY:\"denied\""));
        CHECK(t.waitFor("done in"));
        CHECK(t.send("next\r"));
        CHECK(t.waitFor("REPLY:\"next\""));
        CHECK(t.waitFor("done in"));
    }
    CHECK(t.quit());
    return "";
}

TEST(tui_Approval_Shows_Every_Character) {
    for (bool lineMode : {false, true}) {
        TuiFixture t(80, 24, lineMode);
        CHECK(t.ready());
        CHECK(t.send(lineMode ? "hidden approval\n" : "hidden approval\r"));
        CHECK(t.waitFor("Allow once? [y/N]"));
        CHECK(t.output.find("ls #\\x1b]\r\n") != std::string::npos);
        CHECK(t.output.find("true || rm -rf x #\\x07 \\u009b2K \\u202e") != std::string::npos);
        CHECK(t.send(lineMode ? "n\n" : "n"));
        CHECK(t.waitFor("REPLY:\"denied\""));
        CHECK(t.quit());
    }
    return "";
}

TEST(tui_Transcript_Survives_The_Input_Box) {
    TuiFixture t(80, 24, false, false, true);
    Screen screen(24, 80);
    auto lost = [&](std::initializer_list<const char*> lines) -> std::string {
        screen.feed(t.output);
        const std::string text = screen.text();
        for (const char* line : lines) if (text.find(line) == std::string::npos) return std::string(line) + " vanished from\n" + text;
        return "";
    };
    CHECK(t.ready());
    for (const char* message : {"message one", "message two", "message three"}) {
        CHECK(t.send(std::string(message) + "\r"));
        CHECK(t.waitFor("REPLY:\"" + std::string(message) + "\""));
        CHECK(t.waitFor("done in"));
        CHECK(!t.waitFor("never", 60));
        t.output.erase(0, screen.fed), screen.fed = 0;
        const std::string echo = "> " + std::string(message), reply = "REPLY:\"" + std::string(message) + "\"";
        CHECK_EQ(lost({"pocket ", echo.c_str(), reply.c_str(), "done in"}), "");
        t.output.clear(), screen.fed = 0;
    }
    // A long draft covers the end of the answer only while it is there.
    CHECK(t.send("l1\nl2\nl3\nl4\nl5\nl6\nl7\nl8\nl9"));
    CHECK(t.waitFor("l9"));
    CHECK(!t.waitFor("never", 60));
    CHECK_EQ(lost({"> message one", "> message two", "> message three", "REPLY:\"message three\"", "done in", "... l9"}), "");
    // Nor does a smaller window during a turn eat anything.
    CHECK(t.send("\003first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(!t.waitFor("never", 60));
    screen.feed(t.output);
    winsize small{};
    small.ws_col = 80;
    small.ws_row = 15;
    CHECK(ioctl(t.master, TIOCSWINSZ, &small) == 0);
    screen.resize(15, 80);
    CHECK(kill(t.child, SIGWINCH) == 0);
    CHECK(!t.waitFor("never", 200));
    t.finishFirst();
    CHECK(t.waitFor("REPLY:\"first\""));
    CHECK(!t.waitFor("never", 200));
    CHECK_EQ(lost({"> message three", "REPLY:\"message three\"", "> first", "FIRST_RUNNING", "REPLY:\"first\""}), "");
    CHECK(t.quit());
    return "";
}

TEST(tui_Picker_Takes_The_Highlighted_Row) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("/thinking\r"));
    CHECK(t.waitFor("filter"));
    CHECK(t.send("high\033[B\r"));  // "high" is a level too, but not the one marked
    CHECK(t.waitFor("thinking: xhigh"));
    CHECK(t.send("/thinking\rhigh\r"));
    CHECK(t.waitFor("thinking: high"));
    CHECK(t.send("/model\rorcarouter:z-ai/glm-5.3-fl\r"));  // unfinished, but a valid spec
    CHECK(t.waitFor("model: orcarouter:z-ai/glm-5.3-flash"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Model_Switch_Uses_The_Catalog) {
    TuiFixture t;
    CHECK(t.ready());
    const std::string state = t.home + "/.local/share/pocketharness";
    CHECK(ensureDir(state, 0700).ok);
    CHECK(atomicWriteFile(state + "/catalog.json", R"({"providers":{"orcarouter":{"fetched":1,"models":[{"id":"z-ai/new","ctx":123400,"in":1,"out":2}]}}})", 0600).ok);
    CHECK(t.send("/model orcarouter:z-ai/new\r"));
    CHECK(t.waitFor("model: orcarouter:z-ai/new"));
    CHECK(t.waitFor("/123.4k"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Control_Words_In_Any_Case) {
    TuiFixture t(80, 24, false, false, true);
    CHECK(t.ready());
    CHECK(t.send("/reminder Keep it short.\r"));
    CHECK(t.waitFor("reminder saved"));
    CHECK(t.send("/reminder Clear\r"));
    CHECK(t.waitFor("reminders cleared"));
    CHECK(t.send("/goal hold\r"));
    CHECK(t.waitFor("GOAL_RUNNING"));
    CHECK(t.send("held\r/goal Status\r"));
    CHECK(t.waitFor("goal: active"));
    CHECK(t.send("/goal Pause\r"));
    CHECK(t.waitFor("goal pause requested"));
    CHECK(t.waitFor("(paused;"));
    CHECK(t.send("/queue Clear\r"));
    CHECK(t.waitFor("queue: 0 "));
    CHECK(t.send("/goal CLEAR\r"));
    CHECK(t.waitFor("goal: none"));
    CHECK(t.send("/resume LAST\r"));
    CHECK(t.waitFor("continuing session: "));
    CHECK(t.quit());
    return "";
}

TEST(tui_Messages_May_Start_With_A_Path) {
    for (bool lineMode : {false, true}) {
        TuiFixture t(80, 24, lineMode);
        CHECK(t.ready());
        CHECK(t.send("/etc/hosts looks wrong\r"));
        CHECK(t.waitFor("REPLY:\"/etc/hosts looks wrong\""));
        CHECK(t.send("/nonsense\r"));
        CHECK(t.waitFor("unknown command /nonsense"));
        CHECK(t.quit());
    }
    return "";
}

TEST(tui_Line_Mode_Continues_After_An_Interrupt) {
    TuiFixture t(80, 24, true);
    CHECK(t.ready());
    CHECK(t.send("cancel\n"));
    CHECK(t.waitFor("CANCEL_RUNNING"));
    CHECK(t.send("\003"));
    CHECK(t.send("still there?\n"));
    CHECK(t.waitFor("REPLY:\"still there?\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Split_Escape_Sequences_Keep_Their_Meaning) {
    TuiFixture t;
    CHECK(t.ready());
    // Slow links deliver a paste mark in two halves.
    for (const auto& [first, second] : {std::pair<const char*, const char*>{"\033[20", "0~one\rtwo\033[201~\r"},
                                        {"\033[200~one\rtwo\033[20", "1~\r"}, {"\033[200~one\rtwo\033", "\033[201~\r"}}) {
        t.output.clear();
        CHECK(t.send(first));
        CHECK(!t.waitFor("REPLY:", 150));
        CHECK(t.send(second));
        CHECK(t.waitFor("REPLY:\"one\\ntwo\""));
    }
    // One whose end never comes does not lock the keyboard.
    CHECK(t.send("\033[200~stuck\r"));
    CHECK(!t.waitFor("REPLY:\"stuck", 100));
    CHECK(t.send("\003"));
    CHECK(!t.waitFor("REPLY:\"stuck", 100));
    CHECK(t.send("free\r"));
    CHECK(t.waitFor("REPLY:\"free\""));
    // History passes through entries of several lines and back to the draft.
    CHECK(t.send("older\r"));
    CHECK(t.waitFor("REPLY:\"older\""));
    CHECK(t.send("x\ny\r"));
    CHECK(t.waitFor("REPLY:\"x\\ny\""));
    CHECK(t.waitFor("done in"));
    t.output.clear();
    CHECK(t.send("draft\033[A\033[A\033[A\r"));  // to its last line, its first, the entry before
    CHECK(t.waitFor("REPLY:\"older\""));
    CHECK(t.send("draft\033[A\033[A\033[B\033[B\r"));
    CHECK(t.waitFor("REPLY:\"draft\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_A_Fence_In_The_Reasoning_Ends_With_It) {
    for (bool lineMode : {false, true}) {
        TuiFixture t(80, 24, lineMode);
        CHECK(t.ready());
        CHECK(t.send("open fence\r"));
        CHECK(t.waitFor("int x;"));
        CHECK(t.waitFor("plain bold"));  // rendered, not quoted as code
        CHECK(t.quit());
    }
    return "";
}

TEST(tui_Queued_Picker_Owns_Its_Typeahead) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    // An older queued user turn must not consume the picker's arrow keys.
    CHECK(t.send("older\r/thinking\r\033[B\033[B\r"));
    CHECK(t.waitFor("queued 2"));
    CHECK(!t.waitFor("thinking: none", 80));
    t.finishFirst();
    CHECK(t.waitFor("REPLY:\"older\""));
    CHECK(t.waitFor("thinking: none"));
    CHECK(t.output.find("REPLY:\"older\"") < t.output.find("thinking: none"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Queued_Picker_Escape_Holds_Work) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.send("/thinking\r\033[B\033[B\r"));
    CHECK(t.waitFor("picker waiting"));
    CHECK(t.send("\033"));
    CHECK(t.waitFor("(paused;"));
    CHECK(!t.waitFor("thinking: none", 100));
    CHECK(t.send("/queue resume\r"));
    CHECK(t.waitFor("thinking: none"));
    CHECK(t.send("composer restored\r"));
    CHECK(t.waitFor("REPLY:\"composer restored\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Queued_Picker_Keys_Never_Approve) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("delayed approval\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.send("/thinking\r\033[200~yes\033[201~\025high\r"));
    CHECK(t.waitFor("picker waiting"));
    t.finishFirst();
    CHECK(t.waitFor("Allow once? [y/N]"));
    CHECK(!t.waitFor("allowed once", 80));
    CHECK(t.send("n"));
    CHECK(t.waitFor("REPLY:\"denied\""));
    CHECK(t.waitFor("thinking: high"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Queued_Models_Picker_Keeps_Split_Sequences) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.send("/models\r"));
    CHECK(t.waitFor("picker waiting"));
    t.output.clear();
    CHECK(t.send("\033["));
    CHECK(t.waitFor("picker waiting"));
    CHECK(t.send("B\033[B\033[B\033[B\rglm\r"));
    t.finishFirst();
    CHECK(t.waitFor("subagent: glm (saved)"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Queued_Picker_Overflow_Preserves_Paste_Boundary) {
    // Exercise an ordinary paste, a split start delimiter at the limit, and
    // nested ESC bytes that must not masquerade as a paste terminator.
    const std::vector<std::string> starts = {
        "\033[200~" + std::string(68000, 'x'),
        std::string(65527, 'x') + "\033[200~" + std::string(3000, 'x'),
        "\033[200~" + std::string(65522, 'x') + "\033\033[201~" + std::string(3000, 'x')
    };
    for (const auto& start : starts) {
    TuiFixture t;
    CHECK(t.ready());
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.send("/thinking\r"));
    CHECK(t.waitFor("picker waiting"));
    CHECK(t.sendDraining(start + "\r/goal clear\003OVERFLOW_TAIL\033[201~"));
    CHECK(t.waitFor("queued picker input full"));
    CHECK(t.waitFor("OVERFLOW_TAIL"));
    CHECK(t.waitFor("(paused;"));
    CHECK(t.output.find("goal clear requested") == std::string::npos);
    CHECK(t.output.find("REPLY:") == std::string::npos);
    CHECK(t.send("\003/queue clear\r"));
    CHECK(t.waitFor("queue: 0 held"));
    CHECK(t.send("after overflow\r"));
    CHECK(t.waitFor("REPLY:\"after overflow\""));
    CHECK(t.quit());
    }
    return "";
}

TEST(tui_Session_Identity_And_Resume_Last) {
    TuiFixture t(80, 24, false, false, true);
    CHECK(t.ready());
    CHECK(t.waitFor("session " + kCurrentSession));
    CHECK(t.send("/resume last\r"));
    CHECK(t.waitFor("continuing session: " + kPreviousSession));
    CHECK(t.waitFor("session " + kPreviousSession));
    CHECK(t.send("/session\r"));
    CHECK(t.waitFor("messages: 2"));
    CHECK(t.send("follow up\r"));
    CHECK(t.waitFor("REPLY:\"follow up\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Session_Picker_And_Failed_Resume_Keep_Current) {
    TuiFixture t(80, 24, false, false, true);
    CHECK(t.ready());
    CHECK(t.send("/sessions\r"));
    CHECK(t.waitFor("Resume a session"));
    CHECK(t.waitFor("active (unavailable)"));
    CHECK(t.output.find(kForeignSession) == std::string::npos);
    CHECK(t.send("\033"));
    CHECK(t.waitFor("session unchanged"));
    CHECK(t.send("/resume " + kCurrentSession + "\r"));
    CHECK(t.waitFor("already in session"));
    CHECK(t.send("/resume missing\r"));
    CHECK(t.waitFor("session not found: missing"));
    CHECK(t.send("/resume " + kForeignSession + "\r"));
    CHECK(t.waitFor("session belongs to workspace"));
    CHECK(t.send("/resume " + kLockedSession + "\r"));
    CHECK(t.waitFor("is active in another process"));
    CHECK(t.send("/sessions\rprevious\r"));
    CHECK(t.waitFor("continuing session: " + kPreviousSession));
    CHECK(t.quit());
    return "";
}

TEST(tui_Session_Resume_Does_Not_Migrate_Queued_Input) {
    TuiFixture t(80, 24, false, false, true);
    CHECK(t.ready());
    CHECK(t.send("first\r"));
    CHECK(t.waitFor("FIRST_RUNNING"));
    CHECK(t.send("/resume last\r"));
    CHECK(t.waitFor("pause active work with Esc"));
    CHECK(t.send("held follow-up\r"));
    CHECK(t.waitFor("queued 1"));
    CHECK(t.send("\033"));
    CHECK(t.waitFor("(paused;"));
    CHECK(t.send("/resume last\r"));
    CHECK(t.waitFor("finish or clear your draft and held follow-ups"));
    CHECK(t.output.find("continuing session:") == std::string::npos);
    CHECK(t.send("/queue clear\r"));
    CHECK(t.waitFor("queue: 0 held"));
    CHECK(t.send("/resume last\rtypeahead stays here\r"));
    CHECK(t.waitFor("finish or clear buffered input"));
    CHECK(t.waitFor("REPLY:\"typeahead stays here\""));
    // Wait for a local command to confirm the worker has handed back stdin.
    CHECK(t.send("/session\r"));
    CHECK(t.waitFor("session: " + kCurrentSession));
    CHECK(t.send("/resume last\r"));
    CHECK(t.waitFor("continuing session: " + kPreviousSession));
    CHECK(t.quit());
    return "";
}

TEST(tui_Line_Mode_Resume_Uses_Same_Handoff) {
    TuiFixture t(80, 24, true, false, true);
    CHECK(t.ready());
    // Cooked/pipe input is sequential: lines after /resume intentionally run
    // in the chosen session, including lines already buffered by std::cin.
    CHECK(t.send("/resume last\n/session\nline followup\n"));
    CHECK(t.waitFor("continuing session: " + kPreviousSession));
    CHECK(t.waitFor("messages: 2"));
    CHECK(t.waitFor("REPLY:\"line followup\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Session_Resume_Preserves_Unsent_Images) {
    TuiFixture t(80, 24, false, false, true, true);
    CHECK(t.ready());
    CHECK(t.send("/resume last\r"));
    CHECK(t.waitFor("send attached images before switching"));
    CHECK(t.output.find("continuing session:") == std::string::npos);
    CHECK(t.send("image check\r"));
    CHECK(t.waitFor("IMAGE_COUNT:1"));
    CHECK(t.send("/session\r"));
    CHECK(t.waitFor("session: " + kCurrentSession));
    CHECK(t.send("/resume last\r"));
    CHECK(t.waitFor("continuing session: " + kPreviousSession));
    CHECK(t.send("image check\r"));
    CHECK(t.waitFor("IMAGE_COUNT:0"));
    CHECK(t.quit());
    return "";
}

TEST(tui_Session_Footer_Limits_Streaming_To_Transcript_Region) {
    TuiFixture t(20, 24, false, false, true);
    CHECK(t.ready());
    CHECK(t.send("viewportstream\r"));
    CHECK(t.waitFor("TAIL_READY"));  // force one tail repaint after it is visible
    t.finishFirst();
    CHECK(t.waitFor("REPLY:\"viewportstream\""));
    const std::string regionPrefix = "\033[1;";
    const std::string clearPrevious = "\033[A\r\033[K";
    size_t region = 24, most = 0;
    for (size_t at = 0; at < t.output.size();) {
        if (t.output.compare(at, regionPrefix.size(), regionPrefix) == 0) {
            size_t end = t.output.find('r', at + regionPrefix.size());
            if (end != std::string::npos) {
                std::string rows = t.output.substr(at + regionPrefix.size(), end - at - regionPrefix.size());
                if (rows.find_first_not_of("0123456789") == std::string::npos)
                    region = std::min(region, (size_t)strtoul(rows.c_str(), nullptr, 10));
            }
        }
        size_t count = 0;
        while (t.output.compare(at, clearPrevious.size(), clearPrevious) == 0) {
            ++count;
            at += clearPrevious.size();
        }
        most = std::max(most, count);
        if (!count) ++at;
    }
    CHECK(region < 16);  // identity/model/status wrap into a substantial footer
    CHECK(most < region);
    CHECK(t.quit());
    return "";
}

TEST(tui_Long_Streaming_Line_Stays_In_Viewport) {
    TuiFixture t(40, 12);
    CHECK(t.ready());
    CHECK(t.send("longstream\r"));
    CHECK(t.waitFor("LONG_DONE"));
    const std::string clearPrevious = "\033[A\r\033[K";
    size_t most = 0;
    for (size_t at = 0; (at = t.output.find(clearPrevious, at)) != std::string::npos;) {
        size_t count = 0;
        while (t.output.compare(at, clearPrevious.size(), clearPrevious) == 0) {
            ++count;
            at += clearPrevious.size();
        }
        most = std::max(most, count);
    }
    CHECK(most <= 3);  // four live rows: never erase the older transcript above
    CHECK(t.send("after longstream\r"));
    CHECK(t.waitFor("REPLY:\"after longstream\""));
    CHECK(t.quit());
    return "";
}

TEST(tui_Editor_Layout_Ascii_Fast_Path_Matches_Decoded_Path) {
    // Printable ASCII takes a decode-free path; everything else (tabs, control
    // bytes, multi-byte and wide characters) must still go through the decoder,
    // and the two must agree on wrapping and cursor placement.
    const int widths[] = {1, 2, 3, 7, 8, 40};
    for (int w : widths) {
        // Exactly filling the width must leave the cursor on the next row.
        auto exact = layoutTuiInput({std::string((size_t)w, 'a')}, 0, (size_t)w, "", (size_t)w);
        CHECK(exact.cursorRow == 1 && exact.cursorCol == 0);
        // A wide (2-cell) glyph at the boundary must not be split.
        auto wide = layoutTuiInput({std::string((size_t)w - 1, 'a') + "\xe4\xb8\x80"}, 0, (size_t)w + 1, "", (size_t)w);
        for (const auto& row : wide.rows) CHECK(visibleWidth(row) <= (size_t)w);
        CHECK(wide.cursorCol <= (size_t)w);
        // Tab stops still advance to the next multiple of 8 from the cell.
        auto tab = layoutTuiInput({"a\tb"}, 0, 3, "", 40);
        CHECK_EQ(tab.rows.size(), (size_t)1);
        CHECK_EQ(visibleWidth(tab.rows[0]), (size_t)9);
        // A control byte is not ASCII-printable, so it cannot take the fast
        // path; sanitizeTerminal drops the escape and its argument first, so
        // only "a" survives and the cursor lands right after it.
        auto ctl = layoutTuiInput({"a\x1b" "b"}, 0, 2, "", 40);
        CHECK_EQ(ctl.rows.size(), (size_t)1);
        CHECK_EQ(ctl.rows[0], std::string("a"));
        CHECK(ctl.cursorCol == 1);
    }
    // Mixed ASCII and multi-byte across a wrap boundary.
    auto mixed = layoutTuiInput({"hello \xc3\xa9 world"}, 0, 6, "> ", 9);
    for (const auto& row : mixed.rows) CHECK(visibleWidth(row) <= 9);
    CHECK_EQ(mixed.rows[0], std::string("> hello \xc3\xa9"));
    CHECK_EQ(mixed.cursorRow, (size_t)0);
    CHECK_EQ(mixed.cursorCol, (size_t)8);  // after "> hello " plus the wide glyph
    return "";
}

TEST(tui_Editor_Layout_Wrap_And_Tabs) {
    auto exact = layoutTuiInput({"abcdef"}, 0, 6, "> ", 8);
    CHECK(exact.rows == std::vector<std::string>({"> abcdef", ""}));
    CHECK(exact.cursorRow == 1 && exact.cursorCol == 0);
    auto tabs = layoutTuiInput({"a\tb"}, 0, 3, "> ", 10);
    CHECK(tabs.rows == std::vector<std::string>({"> a     b"}));
    CHECK(tabs.cursorRow == 0 && tabs.cursorCol == 9);
    auto multiline = layoutTuiInput({"one", "two"}, 0, 1, "> ", 80);
    CHECK(multiline.rows == std::vector<std::string>({"> one", "... two"}));
    CHECK(multiline.cursorRow == 0 && multiline.cursorCol == 3);
    auto huge = layoutTuiInput({std::string(10000, 'x')}, 0, 9000, "> ", 40);
    CHECK(huge.cursorRow == 225 && huge.cursorCol == 2);
    for (const auto& row : huge.rows) CHECK(visibleWidth(row) <= 40);
    return "";
}

TEST(tui_Unicode_Columns) {
    struct Locale {
        locale_t value = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
        locale_t old = value ? uselocale(value) : (locale_t)0;
        ~Locale() { if (value) { uselocale(old); freelocale(value); } }
    } locale;
    CHECK(locale.value != nullptr);
    CHECK(visibleWidth("你好") == 4);
    CHECK(visibleWidth("é") == 1);
    auto wrap = layoutTuiInput({"éx"}, 0, 4, "> ", 3);
    CHECK(wrap.rows == std::vector<std::string>({"> é", "x"}));
    CHECK(wrap.cursorRow == 1 && wrap.cursorCol == 1);
    auto wide = layoutTuiInput({"你好"}, 0, 6, "", 3);
    CHECK(wide.rows == std::vector<std::string>({"你", "好"}));
    CHECK(wide.cursorRow == 1 && wide.cursorCol == 2);

    CHECK_EQ(wrappedRows("", 80), 1);
    CHECK_EQ(wrappedRows(std::string(80, 'x'), 80), 1);
    CHECK_EQ(wrappedRows(std::string(81, 'x'), 80), 2);
    CHECK_EQ(wrappedRows("\033[1m" + std::string(80, 'x') + "\033[0m", 80), 1);
    CHECK_EQ(wrappedRows(std::string(78, 'x') + "\t\ty", 80), 1);  // a tab stops at the edge
    // A wide character never straddles the edge: 40 + 40 + 1, not 162 / 81.
    std::string chinese;
    for (int i = 0; i < 81; ++i) chinese += "你";
    CHECK_EQ(wrappedRows(chinese, 81), 3);
    return "";
}

TEST(tui_Hidden_Characters_Are_Spelled_Out) {
    CHECK_EQ(spellOut("rm -rf a\n\techo é 你好"), "rm -rf a\n\techo é 你好");
    CHECK_EQ(spellOut("a\033]b\r\x7f"), "a\\x1b]b\\x0d\\x7f");
    CHECK_EQ(spellOut("\xc2\x9b" "2K"), "\\u009b2K");
    CHECK_EQ(spellOut("\xe2\x80\xaex\xef\xbb\xbf\xf3\xa0\x81\x81"), "\\u202ex\\ufeff\\ue0041");
    CHECK_EQ(spellOut("a\x9b" "b\xe2"), "a\\x9b" "b\\xe2");  // stray bytes
    CHECK_EQ(spellOut("\xc0\x9b"), "\\xc0\\x9b");              // so is an escape in a longer spelling
    // Elsewhere these are dropped, in both spellings of the control.
    CHECK_EQ(sanitizeTerminal("a\xc2\x9b" "2Kb\xc2\x9d" "c é"), "a2Kbc é");
    return "";
}

TEST(tui_RenderLine) {
    bool fence = false;
    CHECK(renderLine("# Title", fence).find("Title") != std::string::npos);
    CHECK(!fence);
    CHECK(renderLine("- item", fence).find("item") != std::string::npos);
    renderLine("```", fence);
    CHECK(fence);
    std::string code = renderLine("rm -rf x", fence);
    CHECK(code.find("rm -rf x") != std::string::npos);
    renderLine("```", fence);
    CHECK(!fence);
    CHECK(renderLine("use `code` here", fence).find("code") != std::string::npos);
    // Untrusted escape sequences are neutralized, never passed through.
    std::string evil = renderLine("\033]0;pwned\a\033[2Jtext", fence);
    CHECK(evil.find("\033") == std::string::npos && evil.find("text") != std::string::npos);
    std::string c0 = renderLine("a\x01\x07" "b", fence);
    CHECK(c0.find("ab") != std::string::npos);
    return "";
}

TEST(tui_VisibleWidth) {
    CHECK(visibleWidth("hello") == 5);
    CHECK(visibleWidth("") == 0);
    // ANSI color sequences are zero-width (prompt width math depends on this).
    CHECK(visibleWidth("\033[1mhi\033[0m") == 2);
    CHECK(visibleWidth("\033]0;title\aok") == 2);
    // Tabs advance to 8-column stops, like the terminal does.
    CHECK(visibleWidth("a\tb") == 9);
    CHECK(visibleWidth("\t") == 8);
    // C0 controls / DEL are dropped, multibyte chars count 1.
    CHECK(visibleWidth("a\x01\x07" "b") == 2);
    CHECK(visibleWidth("\xc3\xa9") == 1);
    return "";
}

TEST(tui_FmtK) {
    CHECK(fmtK(0) == "0");
    CHECK(fmtK(999) == "999");
    CHECK(fmtK(1000) == "1k");
    CHECK(fmtK(12400) == "12.4k");
    CHECK(fmtK(200000) == "200k");
    CHECK(fmtK(1500000) == "1.5M");
    CHECK(fmtK(-5) == "0");
    CHECK(fmtK(999949) == "999.9k");
    CHECK(fmtK(999950) == "1.0M");  // %.1f would print "1000.0k"
    CHECK(fmtK(999999) == "1.0M");
    return "";
}

TEST(tui_BusyLine) {
    unsetenv("POCKET_NO_ANIM");
    CHECK(busyLine(1000, 0, 2, true, "Enter queue · Esc pause") ==
          "paused · queued 2 · Enter queue · Esc pause");
    CHECK(busyLine(0, 0, 0, false, "Enter queue · Esc pause") ==
          "⠋ working · queued 0 · Enter queue · Esc pause");
    CHECK(busyLine(150, 0, 0, false, "h") == "⠙ working · queued 0 · h");
    CHECK(busyLine(1000, 0, 0, false, "h") == "⠋ working 1s · queued 0 · h");
    CHECK(busyLine(12500, 500, 3, false, "approval: y/N") ==
          "⠋ working 12s · queued 3 · approval: y/N");
    CHECK(busyLine(0, 5000, 0, false, "h") == "⠋ working · queued 0 · h");
    setenv("POCKET_NO_ANIM", "1", 1);
    CHECK(busyLine(150, 0, 0, false, "h") == "• working · queued 0 · h");
    CHECK(busyLine(2000, 0, 0, false, "h") == "• working 2s · queued 0 · h");
    CHECK(busyLine(125000, 0, 0, false, "h", "thinking") == "• thinking 2m05s · queued 0 · h");
    CHECK(busyLine(40000, 0, 1, false, "h", "bash", 20000) == "• bash 40s · quiet 20s · queued 1 · h");
    CHECK(busyLine(40000, 0, 1, false, "h", "bash", 30000) == "• bash 40s · queued 1 · h");
    unsetenv("POCKET_NO_ANIM");
    return "";
}

TEST(tui_PickFilter) {
    std::vector<std::string> labels = {"glm = orcarouter:z-ai/glm", "deepseek = deepseek:chat"};
    CHECK(pickFilter(labels, "").size() == 2);
    auto g = pickFilter(labels, "GLM");
    CHECK(g.size() == 1 && g[0] == 0);  // case-insensitive
    auto d = pickFilter(labels, "deep");
    CHECK(d.size() == 1 && d[0] == 1);
    CHECK(pickFilter(labels, "zzz").empty());
    return "";
}

TEST(tui_CutBytes) {
    CHECK(cutBytes("hello", 10) == "hello");
    CHECK(cutBytes("hello", 3) == "hel");
    // Never splits a UTF-8 sequence: "é" is 2 bytes, cut at 1 keeps nothing.
    CHECK(cutBytes("a\xc3\xa9" "b", 2) == "a");
    CHECK(cutBytes("a\xc3\xa9" "b", 3) == "a\xc3\xa9");
    return "";
}
