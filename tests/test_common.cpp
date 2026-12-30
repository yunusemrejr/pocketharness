// PocketHarness tests - shared helpers: base64.
#include "mini.h"

#include "../src/common.h"

using namespace pocket;
using namespace pocket::test;

TEST(common_Base64_Vectors) {
    CHECK_EQ(base64Encode(""), std::string(""));
    CHECK_EQ(base64Encode("f"), std::string("Zg=="));
    CHECK_EQ(base64Encode("fo"), std::string("Zm8="));
    CHECK_EQ(base64Encode("foo"), std::string("Zm9v"));
    CHECK_EQ(base64Encode("foob"), std::string("Zm9vYg=="));
    CHECK_EQ(base64Encode("fooba"), std::string("Zm9vYmE="));
    CHECK_EQ(base64Encode("foobar"), std::string("Zm9vYmFy"));
    // Binary incl. NUL and 0xFF round-trips through the alphabet only.
    std::string bin("\x00\xff\x10\x80", 4);
    std::string enc = base64Encode(bin);
    CHECK_EQ(enc.size(), (size_t)8);
    for (char c : enc)
        CHECK((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '+' || c == '/' || c == '=');
    return "";
}

TEST(common_Base64_Decodes_Every_Spelling_And_Refuses_The_Rest) {
    std::string bin, out;
    for (int i = 0; i < 770; ++i) bin += (char)(i * 7 % 256);
    for (size_t n : {0, 1, 2, 3, 4, 5, 255, 770}) {
        const std::string text = base64Encode(std::string_view(bin).substr(0, n));
        CHECK(base64Decode(text, out) && out == bin.substr(0, n));
        CHECK(base64Decode(text.substr(0, text.find('=')), out) && out == bin.substr(0, n));
    }
    CHECK(base64Decode("-_-_", out) && base64Encode(out) == "+/+/");  // URL-safe
    CHECK(base64Decode("Zm9v\r\nYmFy\n", out) && out == "foobar");
    for (const char* bad : {"Zm9v!", "Zm9vY", "Zg==Zg==", "Zm 9v", "Z\x80mv"}) CHECK(!base64Decode(bad, out));
    return "";
}

TEST(common_Terminal_CSI_Punctuation_Does_Not_Eat_Text) {
    CHECK_EQ(pocket::sanitizeTerminal("a\033[2~hello\033[?25lb"), std::string("ahellob"));
    CHECK_EQ(pocket::sanitizeTerminal("a\0337b"), std::string("ab"));
    return "";
}

TEST(common_EnsureDir_Separates_Every_Relative_Component) {
    std::string ws = makeTempDir("pocket-ed");
    CHECK(!ws.empty());
    // A one-character prefix is still a component: "a/b" must not mkdir "ab".
    CHECK(ensureDir(ws + "/a/b/c", 0755).ok);
    CHECK(access((ws + "/a/b/c").c_str(), F_OK) == 0);
    CHECK(access((ws + "/a/bc").c_str(), F_OK) != 0);
    CHECK(access((ws + "/ab").c_str(), F_OK) != 0);
    // Repeated and absolute separators stay well-formed.
    CHECK(ensureDir(ws + "/a//b//c", 0755).ok);
    CHECK(ensureDir(ws + "/a/b/./c", 0755).ok);
    // A relative output path is what "pocket kit mix a/b/out.wav" resolves to.
    CHECK(ensureDir(ws + "/out/dir", 0755).ok);
    CHECK(writeOutputFile(ws + "/out/dir/f.txt", "x").ok);
    CHECK_EQ(readFileBounded(ws + "/out/dir/f.txt", 10).value, std::string("x"));
    rmRf(ws);
    return "";
}

TEST(common_Atomic_Write_Leaves_Special_Files_Alone) {
    const std::string dir = makeTempDir("pocket-write");
    CHECK(mkfifo((dir + "/pipe").c_str(), 0600) == 0 && symlink("pipe", (dir + "/link").c_str()) == 0);
    for (const char* name : {"/pipe", "/link"}) {
        auto r = atomicWriteFile(dir + name, "x");
        CHECK(!r.ok && r.error.find("not a regular file") != std::string::npos);
    }
    struct stat st{};
    CHECK(stat((dir + "/link").c_str(), &st) == 0 && S_ISFIFO(st.st_mode));
    CHECK(atomicWriteFile(dir + "/plain", "a").ok && atomicWriteFile(dir + "/plain", "b").ok);
    CHECK_EQ(readFileBounded(dir + "/plain", 10).value, "b");
    rmRf(dir);
    return "";
}

TEST(common_Closest_Name_Finds_Typos_Not_Strangers) {
    const std::vector<std::string> known = {"default_model", "thinking", "providers", "port", "max_tokens"};
    CHECK_EQ(closestName(known, "default_modle"), std::string("default_model"));
    CHECK_EQ(closestName(known, "max_token"), std::string("max_tokens"));
    CHECK_EQ(closestName(known, "prot"), std::string("port"));
    CHECK(closestName(known, "temperature").empty() && closestName({}, "x").empty());
    return "";
}
