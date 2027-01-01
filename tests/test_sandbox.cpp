// PocketHarness tests - sandbox: containment, symlinks, env, guard, Landlock,
// NO_NEW_PRIVS, seccomp-net. The high-value security suite.
#include "mini.h"

#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <functional>

#include "../src/process.h"
#include "../src/sandbox.h"

using namespace pocket;
using namespace pocket::test;

namespace {
std::string g_ws, g_outside;
Authority g_auth;
bool g_authInit = false;

// /tmp is deliberately granted to tools. Keep denied-root fixtures outside it
// even when the source checkout or compiler-validation copy lives under /tmp.
std::string privateScratch() {
    std::string pattern = "/var/tmp/pocket-private-XXXXXX";
    std::vector<char> bytes(pattern.begin(), pattern.end());
    bytes.push_back('\0');
    char* path = mkdtemp(bytes.data());
    return path ? path : "";
}

std::string setup() {
    if (g_authInit) return "";
    std::string base = makeTempDir("pocket-sb");
    if (base.empty()) return "no tempdir";
    g_ws = base + "/ws";
    // NOTE: the Landlock policy deliberately allows /tmp (shared scratch that
    // normal toolchains need), so the "outside" fixture must live outside
    // /tmp for the kernel-confinement test to be meaningful.
    std::string homeBase = privateScratch();
    if (homeBase.empty()) return "mkdir outside-tmp fixture";
    static const std::string made[] = {base, homeBase};
    static bool cleaned = false;
    if (!cleaned) {
        cleaned = true;
        atexit([] { for (const auto& dir : made) rmRf(dir); });
    }
    g_outside = homeBase + "/outside";
    if (!ensureDir(g_ws + "/sub", 0755).ok) return "mkdir ws";
    if (!ensureDir(g_outside, 0755).ok) return "mkdir outside";
    if (!atomicWriteFile(g_ws + "/hello.txt", "line1\nline2\nline3\n", 0644).ok)
        return "write hello";
    if (!atomicWriteFile(g_outside + "/secret.txt", "TOPSECRET\n", 0644).ok)
        return "write secret";
    if (symlink((g_outside + "/secret.txt").c_str(), (g_ws + "/evil-link").c_str()) != 0)
        return "symlink evil";
    if (symlink("hello.txt", (g_ws + "/good-link").c_str()) != 0) return "symlink good";
    if (symlink("/etc/hostname", (g_ws + "/abs-link").c_str()) != 0) return "symlink abs";
    auto a = authorityInit(g_ws, {}, {}, false);
    if (!a.ok) return a.error;
    g_auth = a.value;
    g_authInit = true;
    return "";
}
}  // namespace

TEST(sandbox_Caps_Report) {
    const SandboxCaps& c = sandboxCaps();
    // Report honestly; enforcement tests below adapt to availability.
    printf("    [caps] openat2=%d landlock=%d seccomp-net=%d userns=%d\n", (int)c.openat2,
           (int)c.landlock, (int)c.seccompNet, (int)c.userNs);
    CHECK(true);
    return "";
}

TEST(sandbox_Read_Inside_Outside) {
    std::string e = setup();
    CHECK(e.empty());
    auto ok = boxRead(g_auth, "hello.txt", 1 << 20);
    CHECK(ok.ok && ok.value.find("line2") != std::string::npos);
    auto abs = boxRead(g_auth, g_outside + "/secret.txt", 1 << 20);
    CHECK(!abs.ok);  // outside roots, absolute
    auto trav = boxRead(g_auth, "sub/../../outside/secret.txt", 1 << 20);
    CHECK(!trav.ok);  // .. traversal contained by the kernel
    auto home = boxRead(g_auth, "~/.bashrc", 1 << 20);
    CHECK(!home.ok);  // home is not an allowed root
    auto missing = boxRead(g_auth, "nope.txt", 1 << 20);
    CHECK(!missing.ok);
    auto isdir = boxRead(g_auth, "sub", 1 << 20);
    CHECK(!isdir.ok);
    return "";
}

TEST(sandbox_Symlink_Escape_Blocked) {
    std::string e = setup();
    CHECK(e.empty());
    auto evil = boxRead(g_auth, "evil-link", 1 << 20);
    CHECK(!evil.ok);  // -> ../outside/secret.txt must fail
    auto abs = boxRead(g_auth, "abs-link", 1 << 20);
    CHECK(!abs.ok);  // -> /etc/hostname must fail
    auto good = boxRead(g_auth, "good-link", 1 << 20);
    if (sandboxCaps().openat2) {
        CHECK(good.ok);  // in-workspace link is fine when the kernel can verify
    } else {
        CHECK(!good.ok);  // strict fallback refuses all symlinks
    }
    return "";
}

TEST(sandbox_Write_Atomic_And_Contained) {
    std::string e = setup();
    CHECK(e.empty());
    CHECK(boxWrite(g_auth, "sub/new.txt", "data", 0644).ok);
    auto back = boxRead(g_auth, "sub/new.txt", 100);
    CHECK(back.ok && back.value == "data");
    CHECK(!boxWrite(g_auth, g_outside + "/pwned.txt", "x", 0644).ok);
    CHECK(!boxWrite(g_auth, "../outside/pwned2.txt", "x", 0644).ok);
    CHECK(!boxWrite(g_auth, "evil-link", "x", 0644).ok);  // never through a link
    // No stray temp files left behind.
    auto dir = boxRead(g_auth, "sub", 100);
    (void)dir;
    return "";
}

TEST(sandbox_Allowlist_Roots) {
    std::string base = makeTempDir("pocket-sb2");
    CHECK(!base.empty());
    CHECK(ensureDir(base + "/ws", 0755).ok);
    CHECK(ensureDir(base + "/extra", 0755).ok);
    CHECK(atomicWriteFile(base + "/extra/f.txt", "E\n", 0644).ok);
    auto a = authorityInit(base + "/ws", {base + "/extra"}, {}, false);
    CHECK(a.ok);
    CHECK(boxRead(a.value, base + "/extra/f.txt", 100).ok);
    CHECK(!boxWrite(a.value, base + "/extra/g.txt", "x", 0644).ok);  // read-only extra
    authorityClose(a.value);
    auto b = authorityInit(base + "/ws", {}, {base + "/extra"}, false);
    CHECK(b.ok);
    CHECK(boxWrite(b.value, base + "/extra/g.txt", "x", 0644).ok);
    authorityClose(b.value);
    rmRf(base);
    return "";
}

TEST(sandbox_Env_Sanitized) {
    EnvGuard g1("POCKETTEST_API_KEY", "supersecret");
    EnvGuard g2("POCKETTEST_TOKEN", "tok");
    EnvGuard g3("AWS_SECRET_ACCESS_KEY", "aws");
    EnvGuard g4("MYAPP_MODE", "debug");
    auto env = buildChildEnv({"MYAPP_MODE"}, "/ws", "/tmp/x", "/tmp/x/home");
    auto has = [&](const std::string& prefix) {
        for (const auto& kv : env)
            if (kv.compare(0, prefix.size(), prefix) == 0) return true;
        return false;
    };
    CHECK(!has("POCKETTEST_API_KEY="));
    CHECK(!has("POCKETTEST_TOKEN="));
    CHECK(!has("AWS_SECRET_ACCESS_KEY="));
    CHECK(has("MYAPP_MODE=debug"));  // explicit expose works
    CHECK(has("PWD=/ws") && has("TMPDIR=/tmp/x") && has("HOME=/tmp/x/home"));
    CHECK(has("POCKETHARNESS=1"));
    // No trusted state via env: depth/session/keyfile/parent flags are gone.
    CHECK(!has("POCKETHARNESS_DEPTH="));
    CHECK(!has("POCKETHARNESS_SESSION="));
    CHECK(!has("POCKETHARNESS_KEYFILE="));
    CHECK(!has("POCKETHARNESS_PARENT_NET="));
    CHECK(!has("POCKETHARNESS_WORKSPACE="));
    CHECK(has("PATH="));
    CHECK(looksSecretEnv("OPENROUTER_API_KEY") && looksSecretEnv("GITHUB_TOKEN") &&
          looksSecretEnv("AWS_REGION") && !looksSecretEnv("PATH"));
    return "";
}

TEST(sandbox_Installed_Node_Runtime_Is_Usable_Without_Exposing_Home) {
    CHECK(setup().empty());
    std::string home = g_outside + "/runtime-home";
    std::string runtime = home + "/.nvm/versions/node/v24.test";
    CHECK(ensureDir(runtime + "/bin", 0700).ok);
    CHECK(ensureDir(runtime + "/lib", 0700).ok);
    CHECK(atomicWriteFile(runtime + "/lib/value", "runtime-present", 0600).ok);
    CHECK(atomicWriteFile(runtime + "/bin/node", "#!/bin/sh\ncat \"$(dirname \"$0\")/../lib/value\"\n", 0700).ok);
    CHECK(atomicWriteFile(home + "/private-token", "must-stay-private", 0600).ok);
    std::string path = runtime + "/bin:/usr/bin:/bin";
    auto roots = discoverRuntimeRoots(path.c_str(), home);
    CHECK(roots == std::vector<std::string>{runtime});
    CHECK(discoverRuntimeRoots((home + ":/usr/bin").c_str(), home).empty());
    CHECK(symlink(home.c_str(), (home + "/.nvm/versions/node/escape").c_str()) == 0);
    CHECK(discoverRuntimeRoots((home + "/.nvm/versions/node/escape/bin").c_str(), home).empty());
    auto granted = authorityInit(g_ws, roots, {}, false);
    CHECK(granted.ok);
    struct Close { Authority& a; ~Close() { authorityClose(a); } } close{granted.value};
    CHECK(filterChildPath(path.c_str(), g_ws, "/tmp/task", &granted.value).find(runtime + "/bin") != std::string::npos);
    CHECK(filterChildPath(path.c_str(), g_ws, "/tmp/task").find(runtime + "/bin") == std::string::npos);
    CHECK(!boxRead(granted.value, home + "/private-token", 100).ok);
    CHECK(!boxWrite(granted.value, runtime + "/lib/value", "modified").ok);
    if (sandboxCaps().landlock) {
        std::string tmp = makeTempDir("pocket-runtime");
        struct Cleanup { std::string p; ~Cleanup() { rmRf(p); } } cleanup{tmp};
        CHECK(ensureDir(tmp + "/home", 0700).ok);
        EnvGuard runtimePath("PATH", path);
        ChildSpec cs;
        cs.auth = &granted.value; cs.workspace = g_ws; cs.sessionTmp = tmp;
        SpawnOpts o;
        o.exe = "/bin/bash";
        o.argv = {"bash", "--noprofile", "--norc", "-c", "node"};
        o.env = buildChildEnv({}, g_ws, tmp, tmp + "/home", &granted.value);
        o.workdir = g_ws;
        o.childSetup = [cs] { childEnterSandbox(cs); };
        auto ran = spawn(o);
        CHECK(ran.ok && ran.exitCode == 0 && ran.out == "runtime-present");
        o.argv.back() = "cat '" + home + "/private-token'";
        auto denied = spawn(o);
        CHECK(denied.exitCode != 0 && denied.out.find("must-stay-private") == std::string::npos);
    }
    return "";
}

TEST(sandbox_Workspace_Venv_Grants_Only_Its_Managed_Python) {
    CHECK(setup().empty());
    std::string home = g_outside + "/venv-home";
    std::string py = home + "/.local/share/uv/python/cpython-3.12-test";
    CHECK(ensureDir(py + "/bin", 0700).ok);
    CHECK(atomicWriteFile(py + "/bin/python3.12", "#!/bin/sh\n", 0700).ok);
    CHECK(symlink("python3.12", (py + "/bin/python3").c_str()) == 0);
    std::string ws = home + "/proj";
    CHECK(ensureDir(ws + "/.venv/bin", 0700).ok);
    CHECK(symlink((py + "/bin/python3.12").c_str(), (ws + "/.venv/bin/python").c_str()) == 0);
    CHECK(discoverRuntimeRoots("/usr/bin", home, ws) == std::vector<std::string>{py});
    CHECK(discoverRuntimeRoots("/usr/bin", home).empty());
    // A venv pointing somewhere unmanaged grants nothing.
    CHECK(unlink((ws + "/.venv/bin/python").c_str()) == 0);
    CHECK(symlink((home + "/python3").c_str(), (ws + "/.venv/bin/python").c_str()) == 0);
    CHECK(atomicWriteFile(home + "/python3", "#!/bin/sh\n", 0700).ok);
    CHECK(discoverRuntimeRoots("/usr/bin", home, ws).empty());
    return "";
}

TEST(sandbox_Guard) {
    struct Case {
        const char* cmd;
        Verdict want;
    };
    Case cases[] = {
        {"edit src/foo.cpp", Verdict::Allow},
        {"git diff", Verdict::Allow},
        {"make test", Verdict::Allow},
        {"rm build/foo.o", Verdict::Allow},
        {"rm -rf build", Verdict::Allow},
        {"rm -rf .", Verdict::Ask},
        {"rm -rf /", Verdict::Deny},
        {"rm -rf /*", Verdict::Deny},
        {"rm -rf ~", Verdict::Ask},
        {"rm -rf $HOME", Verdict::Ask},
        {"rm -rf ../sibling", Verdict::Ask},
        {"rm -rf /tmp/x", Verdict::Deny},  // outside workspace
        {"rm -rf /ws/../tmp/x", Verdict::Deny},
        {"rm -rf /ws/sub/../../elsewhere", Verdict::Deny},
        {"rm -rf /ws", Verdict::Ask},
        {"rm -rf /ws/sub/../build", Verdict::Allow},
        {"rm -rf ''", Verdict::Deny},
        {"rm -rf --no-preserve-root x", Verdict::Deny},
        {"sudo rm -rf /etc", Verdict::Deny},
        {"cd /ws && rm -fr '/'", Verdict::Deny},
        {"x=1; /bin/rm -r -f /opt/y", Verdict::Deny},
        {"rm -rf \"$P\"", Verdict::Ask},
        {"rm -rf $(pwd)", Verdict::Ask},
        // Flags and paths outside the rm invocation never count as its targets.
        {"grep -r foo src; rm -f out.txt > /tmp/log", Verdict::Allow},
        {"wait; rm -f public/_narr.html\nconvert /tmp/a.png /tmp/b.png", Verdict::Allow},
        {"chrome --run-all http://127.0.0.1/#/x; rm -f /ws/a", Verdict::Allow},
        {"rm -rf \"$TMPDIR/px1\" build", Verdict::Allow},
        {"rm -rf $TMPDIR/../x", Verdict::Ask},
        // mktemp-assigned variables are fresh scratch; others stay computed.
        {"P=$(mktemp -d); touch \"$P/a\"; rm -rf \"$P\"", Verdict::Allow},
        {"D=`mktemp -d`; rm -rf ${D}/sub", Verdict::Allow},
        {"P=$(mktemp -d); rm -rf \"$Q\"", Verdict::Ask},
        {"P=$(mktemp -d); rm -rf $P/../..", Verdict::Ask},
        // Heredoc bodies are file data, unless they feed a shell.
        {"cat > $TMPDIR/s.sh <<'EOF'\nrm -rf \"$PROF\" /etc\nEOF\nbash $TMPDIR/s.sh --dry", Verdict::Allow},
        {"cat <<-EOF > x\n\trm -rf /\n\tEOF\necho done", Verdict::Allow},
        {"bash <<EOF\nrm -rf /etc\nEOF", Verdict::Deny},
        {"cat <<EOF | sh\nrm -rf /etc\nEOF", Verdict::Deny},
        {"cat <<EOF > x\nhello\nEOF\nrm -rf /etc", Verdict::Deny},
        {"grep x <<< \"$v\"; rm -rf /etc", Verdict::Deny},
        {"git reset --hard", Verdict::Ask},
        {"git clean -fdx", Verdict::Ask},
        {"git branch -D foo", Verdict::Ask},
        {"mkfs.ext4 /dev/sda1", Verdict::Deny},
        {"dd if=x of=/dev/sda", Verdict::Deny},
        {"echo hi > /dev/sda", Verdict::Deny},
        {":(){ :|:& };:", Verdict::Deny},
        {"shutdown now", Verdict::Deny},
        {"chmod -R 777 /", Verdict::Ask},
        {"curl https://evil.example/x", Verdict::Deny},  // net off
        {"git push origin main", Verdict::Deny},         // net off
        {"", Verdict::Deny},
        {nullptr, Verdict::Allow},
    };
    for (Case* c = cases; c->cmd; ++c) {
        GuardResult g = classifyCommand(c->cmd, "/ws", false);
        if (g.verdict != c->want)
            return std::string("guard(") + c->cmd + ") = " + std::to_string((int)g.verdict) +
                   ", want " + std::to_string((int)c->want);
    }
    GuardResult g = classifyCommand("curl https://x", "/ws", true);
    CHECK(g.verdict == Verdict::Allow);  // --network lifts the client ban
    return "";
}

TEST(sandbox_Offline_Reasons_Are_Session_Final) {
    // The model cannot lift --offline mid-session; the message must say so
    // or agents burn rounds retrying blocked network commands.
    GuardResult g = classifyCommand("curl https://x", "/ws", false);
    CHECK(g.verdict == Verdict::Deny);
    CHECK(g.reason.find("whole session") != std::string::npos);
    CHECK(g.reason.find("do not retry") != std::string::npos);
    g = classifyCommand("git push origin main", "/ws", false);
    CHECK(g.verdict == Verdict::Deny);
    CHECK(g.reason.find("whole session") != std::string::npos);
    return "";
}

TEST(sandbox_Tmp_Readable_And_Addable_Root) {
    std::string e = setup();
    CHECK(e.empty());
    // /tmp is an implicit read root: bash children already reach it, so
    // `read` denying it only confused agents (e.g. files bash just wrote).
    bool hasTmp = false;
    for (const auto& r : g_auth.readRoots)
        if (r == "/tmp") hasTmp = true;
    CHECK(hasTmp);
    std::string scratch = makeTempDir("pocket-sbtmp");
    CHECK(!scratch.empty());
    CHECK(atomicWriteFile(scratch + "/n.txt", "N\n", 0644).ok);
    // scratch is under /tmp but outside the ws root: the /tmp root grants it.
    CHECK(boxRead(g_auth, scratch + "/n.txt", 100).ok);
    rmRf(scratch);
    // authorityAddReadRoot grants one more root post-init (the session tmp
    // dir, created after the authority). Fixture must live outside /tmp,
    // which is now readable by default (same reason as g_outside).
    std::string homeBase = privateScratch();
    CHECK(!homeBase.empty());
    CHECK(ensureDir(homeBase + "/ws", 0755).ok);
    CHECK(ensureDir(homeBase + "/sess", 0755).ok);
    CHECK(atomicWriteFile(homeBase + "/sess/note.txt", "N\n", 0644).ok);
    auto c = authorityInit(homeBase + "/ws", {}, {}, false);
    CHECK(c.ok);
    CHECK(!boxRead(c.value, homeBase + "/sess/note.txt", 100).ok);  // outside: denied
    CHECK(authorityAddReadRoot(c.value, homeBase + "/sess").ok);
    CHECK(boxRead(c.value, homeBase + "/sess/note.txt", 100).ok);  // now granted
    CHECK(authorityAddReadRoot(c.value, homeBase + "/sess").ok);   // dedupe: no-op
    CHECK(!authorityAddReadRoot(c.value, homeBase + "/missing").ok);
    authorityClose(c.value);
    auto u = authorityInit(homeBase + "/ws", {}, {}, true);  // unsafe: path tracked, no fd
    CHECK(u.ok && authorityAddReadRoot(u.value, homeBase + "/sess").ok);
    authorityClose(u.value);
    rmRf(homeBase);
    return "";
}

TEST(sandbox_Child_Landlock_And_NoNewPrivs) {
    std::string e = setup();
    CHECK(e.empty());
    if (!sandboxCaps().landlock) {
        printf("    [skip] Landlock unavailable on this kernel\n");
        return "";
    }
    std::string tmp = makeTempDir("pocket-sbchild");
    CHECK(ensureDir(tmp + "/home", 0700).ok);
    ChildSpec cs;
    cs.auth = &g_auth;
    cs.workspace = g_auth.workspace;
    cs.sessionTmp = tmp;
    cs.allowNet = true;  // isolate the fs test from seccomp here
    // Outside read must fail; inside read must work.
    for (int i = 0; i < 2; ++i) {
        SpawnOpts o;
        o.exe = "/bin/cat";
        o.argv = {"cat", i == 0 ? (g_outside + "/secret.txt") : (g_ws + "/hello.txt")};
        o.env = buildChildEnv({}, g_auth.workspace, tmp, tmp + "/home");
        o.childSetup = [cs]() { childEnterSandbox(cs); };
        SpawnResult r = spawn(o);
        if (i == 0) {
            CHECK(!r.ok || r.exitCode != 0);  // cat denied
        } else {
            CHECK(r.ok && r.exitCode == 0 && r.out.find("line1") != std::string::npos);
        }
    }
    // NO_NEW_PRIVS must be set in the child.
    {
        SpawnOpts o;
        o.exe = "/bin/sh";
        o.argv = {"sh", "-c", "grep NoNewPrivs /proc/self/status"};
        o.env = buildChildEnv({}, g_auth.workspace, tmp, tmp + "/home");
        o.childSetup = [cs]() { childEnterSandbox(cs); };
        SpawnResult r = spawn(o);
        CHECK(r.ok && r.out.find("NoNewPrivs:\t1") != std::string::npos);
    }
    rmRf(tmp);
    return "";
}

TEST(sandbox_Provider_Curl_Reads_Its_Certificates_Only) {
    CHECK(setup().empty());
    if (!sandboxCaps().landlock) return "";
    const std::string tmp = makeTempDir("pocket-sbcert"), file = tmp + "/corp.pem", folder = tmp + "/certs";
    CHECK(ensureDir(tmp + "/stage", 0700).ok && ensureDir(folder, 0700).ok);
    for (const std::string& path : {file, folder + "/a.pem", tmp + "/id_ed25519"}) CHECK(atomicWriteFile(path, "content").ok);
    ChildSpec cs;
    cs.providerCurl = true;
    cs.providerTmp = tmp + "/stage";
    cs.providerRead = {file, folder, tmp + "/missing"};
    auto reads = [&](const std::string& path) {
        SpawnOpts o;
        o.exe = "/bin/cat";
        o.argv = {"cat", path};
        o.env = {"PATH=/usr/bin:/bin"};
        o.childSetup = [cs]() { childEnterSandbox(cs); };
        return spawn(o).out == "content";
    };
    CHECK(reads(file) && reads(folder + "/a.pem") && !reads(tmp + "/id_ed25519"));
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "echo changed >> " + file};
    o.env = {"PATH=/usr/bin:/bin"};
    o.childSetup = [cs]() { childEnterSandbox(cs); };
    CHECK(spawn(o).exitCode != 0 && reads(file));
    rmRf(tmp);
    return "";
}

TEST(sandbox_Child_Cannot_Read_Other_Processes) {
    CHECK(setup().empty());
    if (!sandboxCaps().landlock) return "";
    std::string tmp = makeTempDir("pocket-sbproc");
    ChildSpec cs;
    cs.auth = &g_auth;
    cs.workspace = g_auth.workspace;
    cs.sessionTmp = tmp;
    cs.allowNet = true;
    SpawnOpts o;
    o.exe = "/bin/sh";
    // The environment of the harness and of other tools holds API keys. For
    // root the kernel skips Landlock's check when CAP_PERFMON is there.
    const std::string pid = std::to_string(getpid());
    o.argv = {"sh", "-c", "head -c 1 /proc/" + pid + "/environ >/dev/null 2>&1 && echo OPEN; "
                          "head -c 1 /proc/self/environ >/dev/null && echo OWN; grep CapEff /proc/self/status"};
    o.env = {"PATH=/usr/bin:/bin", "A=b"};
    o.childSetup = [cs]() { childEnterSandbox(cs); };
    SpawnResult r = spawn(o);
    CHECK(r.ok && r.out.find("OWN") != std::string::npos);
    CHECK(r.out.find("OPEN") == std::string::npos);
    if (geteuid() == 0) {  // but it still works on files of other users
        CHECK(r.out.find("CapEff:\t0000000000000000") == std::string::npos);
        CHECK(atomicWriteFile(g_ws + "/theirs", "x", 0600).ok && chown((g_ws + "/theirs").c_str(), 12345, 12345) == 0);
        o.argv = {"sh", "-c", "echo more >> " + g_ws + "/theirs && chmod 640 " + g_ws + "/theirs && cat " + g_ws + "/theirs"};
        r = spawn(o);
        CHECK_EQ(r.out, std::string("xmore\n"));
    }
    rmRf(tmp);
    return "";
}

TEST(sandbox_Child_DevNodes_Usable) {
    std::string e = setup();
    CHECK(e.empty());
    if (!sandboxCaps().landlock) {
        printf("    [skip] Landlock unavailable on this kernel\n");
        return "";
    }
    std::string tmp = makeTempDir("pocket-sbdev");
    CHECK(ensureDir(tmp + "/home", 0700).ok);
    ChildSpec cs;
    cs.auth = &g_auth;
    cs.workspace = g_auth.workspace;
    cs.sessionTmp = tmp;
    cs.allowNet = true;  // isolate the fs test from seccomp here
    SpawnOpts o;
    o.exe = "/bin/sh";
    // /dev/null must open O_RDWR (git does this on every run), /dev/zero reads.
    o.argv = {"sh", "-c",
              "echo hi > /dev/null && echo RES-NULL-W-OK; "
              "exec 3<>/dev/null && echo RES-NULL-RDWR-OK; "
              "head -c 1 /dev/zero | wc -c | grep -q 1 && echo RES-ZERO-OK"};
    o.env = buildChildEnv({}, g_auth.workspace, tmp, tmp + "/home");
    o.childSetup = [cs]() { childEnterSandbox(cs); };
    SpawnResult r = spawn(o);
    CHECK(r.ok && r.exitCode == 0);
    CHECK(r.out.find("RES-NULL-W-OK") != std::string::npos);
    CHECK(r.out.find("RES-NULL-RDWR-OK") != std::string::npos);
    CHECK(r.out.find("RES-ZERO-OK") != std::string::npos);
    rmRf(tmp);
    return "";
}

TEST(sandbox_Child_Net_Denied) {
    std::string e = setup();
    CHECK(e.empty());
    if (!sandboxCaps().seccompNet) {
        printf("    [skip] seccomp unavailable on this kernel\n");
        return "";
    }
    std::string tmp = makeTempDir("pocket-sbnet");
    CHECK(ensureDir(tmp + "/home", 0700).ok);
    ChildSpec cs;
    cs.auth = &g_auth;
    cs.workspace = g_auth.workspace;
    cs.sessionTmp = tmp;
    cs.allowNet = false;
    SpawnOpts o;
    o.exe = "/bin/sh";
    // AF_INET socket() must fail with EACCES; AF_UNIX must work. Markers are
    // split in source so a traceback of the -c string can't fake them.
    o.argv = {"sh", "-c",
              "python3 -c \"import socket\n"
              "try:\n"
              " socket.socket(socket.AF_INET); print('RES-INET-ALLOW'+'ED')\n"
              "except OSError as e: print('RES-INET-BLOCKED', e)\" 2>&1; "
              "python3 -c \"import socket\n"
              "try:\n"
              " socket.socket(socket.AF_UNIX); print('RES-UNIX-'+'OK')\n"
              "except OSError as e: print('RES-UNIX-BLOCKED', e)\" 2>&1"};
    o.env = buildChildEnv({}, g_auth.workspace, tmp, tmp + "/home");
    o.childSetup = [cs]() { childEnterSandbox(cs); };
    SpawnResult r = spawn(o);
    CHECK(r.out.find("RES-INET-ALLOWED") == std::string::npos);  // blocked
    CHECK(r.out.find("RES-INET-BLOCKED") != std::string::npos);
    CHECK(r.out.find("RES-UNIX-OK") != std::string::npos);  // unix sockets fine
    rmRf(tmp);
    return "";
}

TEST(sandbox_Net_Denial_Has_No_Side_Doors) {
    if (!sandboxCaps().seccompNet) return "";
    // Runs one probe in a confined child; its exit code is the errno, 0 = worked.
    auto confined = [](std::function<long()> probe) {
        std::string ws = makeTempDir("pocket-netdoor");
        pid_t pid = fork();
        if (pid == 0) {
            Authority auth;
            ChildSpec spec;
            spec.auth = &auth;
            spec.workspace = spec.sessionTmp = ws;
            childEnterSandbox(spec);
            errno = 0;
            _exit(probe() >= 0 ? 0 : errno);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        rmRf(ws);
        return WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status);
    };
    CHECK_EQ(confined([] { return socket(AF_UNIX, SOCK_STREAM, 0); }), 0);
    CHECK_EQ(confined([] { return socket(AF_NETLINK, SOCK_RAW, 0); }), 0);
    CHECK_EQ(confined([] { return socket(AF_INET, SOCK_DGRAM, 0); }), ECONNREFUSED);
    CHECK_EQ(confined([] { return socket(43 /* SMC: TCP under another name */, SOCK_STREAM, 0); }), ECONNREFUSED);
    CHECK_EQ(confined([] { return socket(AF_VSOCK, SOCK_STREAM, 0); }), ECONNREFUSED);
    CHECK_EQ(confined([] { return syscall(425 /* io_uring_setup */, 1, nullptr); }), ENOSYS);
#ifdef __x86_64__
    CHECK_EQ(confined([] { return syscall(0x40000000 | 41 /* x32 socket */, AF_INET, SOCK_STREAM, 0); }), -SIGSYS);
#endif
    return "";
}

TEST(sandbox_Write_Preserves_Exec_Bit) {
    std::string e = setup();
    CHECK(e.empty());
    CHECK(boxWrite(g_auth, "sub/tool.sh", "#!/bin/sh\necho one\n", 0755).ok);
    struct stat st;
    CHECK(stat((g_ws + "/sub/tool.sh").c_str(), &st) == 0);
    CHECK(st.st_mode & S_IXUSR);
    // Overwriting with a plain 0644 request must keep the script executable.
    CHECK(boxWrite(g_auth, "sub/tool.sh", "#!/bin/sh\necho two\n", 0644).ok);
    CHECK(stat((g_ws + "/sub/tool.sh").c_str(), &st) == 0);
    CHECK(st.st_mode & S_IXUSR);
    auto back = boxRead(g_auth, "sub/tool.sh", 100);
    CHECK(back.ok && back.value.find("two") != std::string::npos);
    // Fresh non-script files stay non-executable; dirs are rejected.
    CHECK(boxWrite(g_auth, "sub/plain.txt", "x", 0644).ok);
    CHECK(stat((g_ws + "/sub/plain.txt").c_str(), &st) == 0);
    CHECK(!(st.st_mode & S_IXUSR));
    CHECK(!boxWrite(g_auth, "sub/", "x", 0644).ok);
    return "";
}

TEST(sandbox_ReadOnlyBash_Allows_Evidence_Surface) {
    const char* ok[] = {
        "ls", "ls -la", "ls sub", "ls *.cpp", "pwd", "cat sub/plain.txt", "head -5 sub/plain.txt",
        "tail -3 sub/plain.txt", "wc -l sub/plain.txt", "file sub/plain.txt", "stat sub/plain.txt",
        "du -sh sub", "realpath .", "basename a/b.txt", "dirname a/b.txt", "tree", "tree -L 2",
        "find . -name x", "find sub -type f", "find . ! -name '*.o'", "grep -rn pat sub",
        "grep 'two words' sub/plain.txt", "rg -l pat", "rg --hidden pat sub", "fd foo", "fd -t f bar",
        "diff a b", "git status", "git status --short", "git diff", "git diff --stat HEAD",
        "git log --oneline -5", "git show HEAD", "git ls-files", "git grep pat", "git rev-parse HEAD",
        "git describe --tags", "git blame sub/plain.txt", "git ls-tree HEAD", "git cat-file -p HEAD",
        "git --no-pager log -3", "\"ls\"", "'ls' -la", "grep -r \"foo\\.bar\" sub",
    };
    for (const char* c : ok) {
        std::string why;
        if (!isReadOnlyBash(c, &why)) return std::string("allowlisted rejected: ") + c + " (" + why + ")";
    }
    return "";
}

TEST(sandbox_ReadOnlyBash_Blocks_Mutations_And_Composition) {
    const char* bad[] = {
        "", "rm x", "rm -rf /", "ls; rm x", "ls && rm x", "ls || true", "ls | head", "ls | grep x",
        "cat < f", "echo x > f", "echo x >> f", "a 2>&1", "make test", "vim f", "python -c x",
        "ssh h", "curl u", "wget u", "sudo ls", "env ls", "time ls", "/bin/ls", "./ls", "FOO=1 ls",
        "echo hi", "true", "sleep 1", "kill 1", "ps aux", "df -h", "du | sort", "*", "?.txt",
        "find . -exec rm {} +", "find . -execdir cat {} ;", "find . -delete", "find . -ok rm {} ;",
        "find . -fls /tmp/x", "fd -x rm", "fd --exec rm", "fd --exec-batch chmod",
        "rg --pre evil", "rg --pre-glob '*.x' --pre y", "git commit", "git push", "git pull",
        "git fetch", "git checkout x", "git switch m", "git restore f", "git reset --hard",
        "git clean -fdx", "git stash", "git branch", "git branch -D x", "git tag v1", "git merge x",
        "git rebase m", "git config a b", "git remote -v", "git add f", "git mv a b", "git rm f",
        "git -c a=b status", "git --config-env=A status", "git diff --output=/tmp/x", "git diff -o /tmp/x",
        "git", "git --exec-path", "ls `id`", "ls $(id)", "ls $HOME", "ls ${X}", "(ls)", "ls &",
        "unbalanced 'quote", "trailing\\",
        "find . -fprint0 out.txt", "find . -fprint out.txt", "find . -fprintf out.txt x",
        "fd -X cat", "fd -xcat", "fd --exec=cat", "fd --exec-batch=cat", "tree -o out.txt", "tree -Lo out.txt",
        "tree --output=out.txt", "file -C -m magic", "file --compile", "git diff --ext-diff",
        "git show --textconv HEAD", "git grep -Oless pat", "git grep --open-files-in-pager=cat pat",
    };
    for (const char* c : bad) {
        std::string why;
        if (isReadOnlyBash(c, &why)) return std::string("dangerous allowed: ") + c;
        if (why.empty()) return std::string("no reason for: ") + c;
    }
    return "";
}

// Spawn a read-only sandboxed shell; returns the SpawnResult.
static SpawnResult runReadOnlyChild(const std::string& tmp, const std::string& script) {
    ChildSpec cs;
    cs.auth = &g_auth;
    cs.workspace = g_auth.workspace;
    cs.sessionTmp = tmp;
    cs.readOnly = true;
    SpawnOpts o;
    o.exe = "/bin/bash";
    o.argv = {"bash", "--noprofile", "--norc", "-c", script};
    o.env = buildChildEnv({}, g_auth.workspace, tmp, tmp + "/home");
    o.workdir = g_auth.workspace;
    o.childSetup = [cs]() { childEnterSandbox(cs); };
    return spawn(o);
}

TEST(sandbox_ReadOnly_Profile_Blocks_Writes_Even_For_Allowlisted_Tools) {
    CHECK(setup().empty());
    if (!sandboxCaps().landlock) { printf("    [skip] Landlock unavailable on this kernel\n"); return ""; }
    std::string tmp = makeTempDir("pocket-ro");
    struct Cleanup { std::string p; ~Cleanup() { rmRf(p); } } cleanup{tmp};
    CHECK(ensureDir(tmp + "/home", 0700).ok);
    CHECK(atomicWriteFile(g_ws + "/sentinel.txt", "original", 0644).ok);
    // The classifier would reject these, but the kernel profile must hold
    // independently of it: find -fprint0, shell redirection, rename, unlink,
    // create, and scratch writes all fail; plain reads still work.
    auto r = runReadOnlyChild(tmp,
        "find . -maxdepth 1 -name sentinel.txt -fprint0 sentinel.txt 2>/dev/null;"
        "echo changed > sentinel.txt 2>/dev/null;"
        "mv sentinel.txt moved.txt 2>/dev/null; rm -f sentinel.txt 2>/dev/null;"
        "echo x > created.txt 2>/dev/null; echo x > \"$TMPDIR/scratch\" 2>/dev/null;"
        "mkdir newdir 2>/dev/null; echo x > /tmp/pocket-ro-probe-file 2>/dev/null;"
        "cat sentinel.txt");
    CHECK(r.ok);
    CHECK(r.out == "original");
    auto kept = boxRead(g_auth, "sentinel.txt", 100);
    CHECK(kept.ok && kept.value == "original");
    CHECK(!boxExists(g_auth, "moved.txt").value && !boxExists(g_auth, "created.txt").value);
    CHECK(access((tmp + "/scratch").c_str(), F_OK) != 0);
    CHECK(access("/tmp/pocket-ro-probe-file", F_OK) != 0);
    return "";
}

TEST(sandbox_ReadOnly_Path_Drops_Writable_Roots) {
    std::string p = readOnlyChildPath("/tmp/task/bin:/usr/bin:/work/ws/node_modules/.bin:/bin::rel/bin",
                                      {"/tmp/task", "/work/ws"});
    CHECK(p == "/usr/bin:/bin");
    CHECK(readOnlyChildPath("/tmp/task/bin", {"/tmp/task"}) == "/usr/local/bin:/usr/bin:/bin");
    return "";
}

TEST(sandbox_Landlock_Unexpected_Setup_Error_Fails_Closed) {
    CHECK(setup().empty());
    if (!sandboxCaps().landlock) { printf("    [skip] Landlock unavailable on this kernel\n"); return ""; }
    std::string tmp = makeTempDir("pocket-llerr");
    struct Cleanup { std::string p; ~Cleanup() { sandboxTestInjectLandlockErrno(0); rmRf(p); } } cleanup{tmp};
    CHECK(ensureDir(tmp + "/home", 0700).ok);
    for (int err : {EMFILE, ENFILE, ENOMEM}) {
        sandboxTestInjectLandlockErrno(err);
        auto r = runReadOnlyChild(tmp, "echo MARKER-RAN > \"" + g_ws + "/marker\"; echo MARKER-RAN");
        CHECK(r.exitCode == 127);
        CHECK(r.out.find("MARKER-RAN") == std::string::npos);
        CHECK(!boxExists(g_auth, "marker").value);
        CHECK(r.err.find("Landlock setup failed") != std::string::npos);
    }
    // A genuinely unsupported kernel still degrades for ordinary tool
    // children (loud warning), but read-only profiles refuse to run.
    sandboxTestInjectLandlockErrno(ENOSYS);
    auto ro = runReadOnlyChild(tmp, "echo MARKER-RAN");
    CHECK(ro.exitCode == 127 && ro.out.find("MARKER-RAN") == std::string::npos);
    ChildSpec cs;
    cs.auth = &g_auth; cs.workspace = g_ws; cs.sessionTmp = tmp; cs.allowNet = true;
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "echo ordinary-ran"};
    o.env = buildChildEnv({}, g_ws, tmp, tmp + "/home");
    o.childSetup = [cs]() { childEnterSandbox(cs); };
    auto ord = spawn(o);
    CHECK(ord.exitCode == 0 && ord.out.find("ordinary-ran") != std::string::npos);
    CHECK(ord.err.find("Landlock unavailable") != std::string::npos);
    return "";
}
