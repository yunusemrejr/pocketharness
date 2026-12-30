// PocketHarness tests - JSON.
#include "mini.h"

#include "../src/json.h"

using namespace pocket;
using namespace pocket::test;
using namespace pocket::json;

TEST(json_Scalars) {
    auto v = parse("null");
    CHECK(v.ok && v.value.isNull());
    v = parse("true");
    CHECK(v.ok && v.value.asBool(false));
    v = parse("false");
    CHECK(v.ok && !v.value.asBool(true));
    v = parse("42");
    CHECK(v.ok && v.value.asInt(-1) == 42);
    v = parse("-3.5e2");
    CHECK(v.ok && v.value.asNum(0) == -350.0);
    v = parse("\"hi\"");
    CHECK(v.ok && v.value.asStr() == "hi");
    return "";
}

TEST(json_Escapes_And_Unicode) {
    auto v = parse(R"("a\nb\t\"q\"\\\/\b\f\r")");
    CHECK(v.ok);
    CHECK_EQ(v.value.asStr(), std::string("a\nb\t\"q\"\\/\b\f\r"));
    v = parse(R"("\u00e9")");  // é
    CHECK(v.ok && v.value.asStr() == "\xc3\xa9");
    v = parse(R"("\ud83d\ude00")");  // 😀 surrogate pair
    CHECK(v.ok && v.value.asStr() == "\xf0\x9f\x98\x80");
    v = parse(R"("\ud800")");  // lone high surrogate
    CHECK(!v.ok);
    CHECK(!parse(R"("\udddd")").ok);  // lone low surrogate (e.g. surrogateescape)
    v = parse(R"("bad \x")");
    CHECK(!v.ok);
    return "";
}

TEST(json_Wire_Parsing_Repairs_Unpaired_Surrogates) {
    const std::string fffd = "\xef\xbf\xbd";
    // A model that splits an emoji across tokens leaves half a pair behind.
    CHECK_EQ(parseWire(R"("a\ud83d")").value.asStr(), "a" + fffd);
    CHECK_EQ(parseWire(R"("\udddd z")").value.asStr(), fffd + " z");
    // Whatever follows the broken half still decodes on its own.
    CHECK_EQ(parseWire(R"("\ud83d\u0041")").value.asStr(), fffd + "A");
    CHECK_EQ(parseWire(R"("\ud83d\ud83d\ude00")").value.asStr(), fffd + "\xf0\x9f\x98\x80");
    CHECK_EQ(parseWire(R"("\ud83d\n")").value.asStr(), fffd + "\n");
    CHECK_EQ(parseWire(R"("\ud83d\ude00")").value.asStr(), std::string("\xf0\x9f\x98\x80"));
    // Only surrogates are lenient; the grammar is the same, and parse() stays strict.
    for (const char* bad : {R"("\ud83d\u00")", R"("\uzzzz")", R"("\x")", "\"\\ud83d", "{\"a\":1,}", "\"\n\""})
        if (parseWire(bad).ok) return std::string("should fail: ") + bad;
    CHECK_EQ(parseWire("\xef\xbb\xbf{\"a\":1}").value.at("a").asInt(), 1L);
    CHECK(!parse("\xef\xbb\xbf{}").ok);
    CHECK(!parse(R"("\ud83d\u0041")").ok);
    CHECK(parse(stringify(parseWire(R"({"k":"\ud800"})").value)).ok);
    return "";
}

TEST(json_Escapes_Between_Plain_Runs_Keep_Every_Byte) {
    // Both directions copy unescaped runs whole: check each boundary, at the
    // start, middle and end of a string and next to another escape.
    std::string text = "\"plain\\\\run\n\ttail çé \x01\x02 mid\x1f";
    CHECK_EQ(stringify(Value(text)), std::string(R"("\"plain\\\\run\n\ttail çé \u0001\u0002 mid\u001f")"));
    for (const std::string& s : {text, std::string(), std::string("x"), std::string("\n"), std::string("a\n"),
                                 std::string("\na"), std::string(100000, 'q') + "\"" + std::string(70000, 'z')}) {
        auto back = parse(stringify(Value(s)));
        CHECK(back.ok);
        CHECK_EQ(back.value.asStr(), s);
    }
    CHECK_EQ(parse(R"("\u00e9x\u00e9\u00e9y")").value.asStr(), std::string("éxééy"));
    CHECK(!parse("\"run then raw\x01control\"").ok);
    CHECK(!parse("\"run then end").ok);
    CHECK(!parse("\"run then backslash\\").ok);
    // Growing an array of large values must move them, never copy.
    static_assert(std::is_nothrow_move_constructible_v<Value>);
    return "";
}

TEST(json_Structures) {
    auto v = parse(R"({"a":[1,2,{"b":null}],"c":{}})");
    CHECK(v.ok);
    CHECK_EQ(v.value.at("a").at(2).at("b").isNull(), true);
    CHECK_EQ(v.value.at("a").size(), (size_t)3);
    CHECK(v.value.has("c") && !v.value.has("zzz"));
    CHECK(v.value.at("missing").isNull());
    CHECK(v.value.at("a").at(99).isNull());
    return "";
}

TEST(json_Malformed) {
    const char* bad[] = {"", "{", "[1,", "{\"a\":}", "[1 2]", "tru", "{,}", "{\"a\":1,}",
                         "00", "01", ".5", "\"unterminated", "[1,]", nullptr};
    for (const char** p = bad; *p; ++p) {
        auto v = parse(*p);
        if (v.ok) return std::string("should fail: ") + *p;
    }
    auto v = parse("{} garbage");
    CHECK(!v.ok);
    // Deep nesting is rejected, not a stack overflow.
    v = parse(std::string(500, '[') + std::string(500, ']'));
    CHECK(!v.ok);
    return "";
}

TEST(json_Serialize_Roundtrip) {
    const char* docs[] = {"null", "true", "42", "-1.5", "\"s\\ntring\"",
                          "[1,\"a\",null,true]", "{\"b\":2,\"a\":[{}]}", nullptr};
    for (const char** p = docs; *p; ++p) {
        auto v = parse(*p);
        CHECK(v.ok);
        auto v2 = parse(stringify(v.value));
        CHECK(v2.ok);
        CHECK_EQ(stringify(v2.value), stringify(v.value));
    }
    // Control chars escape; pretty mode indents deterministically (map order).
    Value o(Object{{"b", Value(1)}, {"a", Value("x\ty")}});
    std::string pretty = stringify(o, true);
    CHECK(pretty.find("\"a\": \"x\\ty\"") != std::string::npos);
    CHECK(pretty.find('\n') != std::string::npos);
    CHECK(parse(pretty).ok);
    return "";
}

TEST(json_Serialize_Only_Unicode_Scalars) {
    // Preserve valid UTF-8, including scalar boundaries, Turkish and emoji.
    std::string valid = "VERİLEN ÇEKLER 😀\x7f\xc2\x80\xdf\xbf\xe0\xa0\x80"
                        "\xed\x9f\xbf\xee\x80\x80\xef\xbf\xbf\xf0\x90\x80\x80\xf4\x8f\xbf\xbf";
    CHECK_EQ(stringify(Value(valid)), "\"" + valid + "\"");
    // Invalid lead/continuation bytes, truncated sequences, overlong encodings,
    // encoded surrogates and values above U+10FFFF must never reach the wire.
    for (const std::string bad : {"\xdd", "\x80", "\xff", "\xc3", "\xe2\x82", "\xf0\x9f\x98",
                                  "\xc0\xaf", "\xe0\x80\x80", "\xf0\x80\x80\x80",
                                  "\xed\xa0\x80", "\xed\xb3\x9d", "\xf4\x90\x80\x80", "\xf8\x88\x80\x80\x80"}) {
        std::string escaped, decoded;
        for (size_t i = 0; i < bad.size(); ++i) { escaped += "\\ufffd"; decoded += "\xef\xbf\xbd"; }
        CHECK_EQ(stringify(Value(bad)), "\"" + escaped + "\"");
        CHECK_EQ(parse(stringify(Value(bad))).value.asStr(), decoded);
        CHECK_EQ(stringify(Value(Object{{bad, bad}})), "{\"" + escaped + "\":\"" + escaped + "\"}");
    }
    CHECK_EQ(stringify(Value("VER\xddLEN \xc3(")), std::string("\"VER\\ufffdLEN \\ufffd(\""));
    CHECK_EQ(stringify(Value(std::string("a\0b", 3))), std::string("\"a\\u0000b\""));
    return "";
}

TEST(json_Serialize_Numbers_Outside_Long_Long_Stay_Finite) {
    // Casting a huge double to long long is undefined behaviour, so the range
    // guard must run before the cast, not after it. These arrive from any
    // provider that echoes a large numeric field back.
    for (const char* text : {"1e300", "-1e300", "1e308", "1e17"}) {
        auto p = parse(text);
        CHECK(p.ok);
        std::string out = stringify(p.value);
        CHECK(out.find("inf") == std::string::npos);
        CHECK(out.find("nan") == std::string::npos);
        CHECK(!out.empty());
    }
    // In-range integers still serialize as plain integers, not 1e+15.
    CHECK_EQ(stringify(parse("42").value), std::string("42"));
    CHECK_EQ(stringify(parse("-42").value), std::string("-42"));
    CHECK_EQ(stringify(parse("0").value), std::string("0"));
    return "";
}

TEST(json_Whole_Numbers_Keep_Every_Digit) {
    // Ids of chats, posts and database rows go beyond what a double can hold.
    for (const char* text : {"1234567890123456789", "-1234567890123456789", "9007199254740993", "9223372036854775807",
                             "-9223372036854775808", "100000000000000000000", "0"})
        CHECK_EQ(stringify(parse(text).value), std::string(text));
    CHECK_EQ(parse("9007199254740993").value.asInt(), 9007199254740993L);
    CHECK_EQ(parse("9007199254740993").value.asNum(), 9007199254740992.0);
    CHECK_EQ(parse("1e300").value.asInt(7), 7L);  // not a long: the default
    CHECK_EQ(stringify(Value(1234567890123456789L)), std::string("1234567890123456789"));
    // Too small for full precision is still a number; too large is not.
    CHECK(parse("1e-310").value.asNum() > 0 && parse("1e-999").ok && !parse("1e999").ok);
    // A number is a number, however it is written.
    CHECK_EQ(stringify(parse("[1.0,1e3,2.5,-0,-0.0,1e-7]").value), std::string("[1,1000,2.5,0,0,1e-07]"));
    CHECK(parse("3").value.isNum() && parse("3.5").value.isNum() && parse("3.0").value.asInt() == 3);
    return "";
}

TEST(json_Merge_Patch_Follows_Rfc_7386) {
    auto merged = [](const char* target, const char* patch) {
        auto t = json::parse(target).value;
        json::mergePatch(t, json::parse(patch).value);
        return json::stringify(t);
    };
    CHECK_EQ(merged(R"({"a":{"b":1,"c":2}})", R"({"a":{"b":3,"c":null},"d":[1]})"), std::string(R"({"a":{"b":3},"d":[1]})"));
    CHECK_EQ(merged(R"({"a":[1,2]})", R"({"a":{"x":null,"y":1}})"), std::string(R"({"a":{"y":1}})"));
    CHECK_EQ(merged(R"({"a":1})", R"("text")"), std::string(R"("text")"));
    CHECK_EQ(merged(R"({"a":1})", R"({"missing":null})"), std::string(R"({"a":1})"));
    return "";
}
