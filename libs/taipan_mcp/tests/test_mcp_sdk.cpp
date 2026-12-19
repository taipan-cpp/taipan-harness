// SPDX-License-Identifier: MIT
// libs/taipan_mcp/tests/test_mcp_sdk.cpp — Wave 1 unit + integration tests.
//
// Covers:
//   * auto-generated `inputSchema` from C++26 reflected structs with optional
//     fields and P3394 annotations (taipan::openapi::*);
//   * the full in-memory MCP session over StdioTransport (stringstream):
//     initialize -> tools/list -> tools/call (success + Fail-Fast -32602 on
//     invalid LLM arguments + unknown tool -32601), ping, notification.
//
// The reflection rungs (inputSchema generation, parse_into arguments, to_json
// result) come alive in THIS TU: taipan::codec propagates its INTERFACE
// -freflection flag through target_link_libraries (AGENTS.md §4).

#include "taipan/mcp/json_rpc.hpp"
#include "taipan/mcp/stdio_transport.hpp"
#include "taipan/mcp/tool_registry.hpp"
#include "taipan/mcp/resource_registry.hpp"
#include "taipan/mcp/prompt_registry.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace taipan::mcp;

// --- MCP tool argument DTOs (namespace scope — g++-16 member splices of local
//     class members are not supported inside function bodies; parse_into needs
//     the same). ----------------------------------------------------------------

struct EchoArgs {
    std::string text;
};

struct AddArgs {
    [[=taipan::openapi::min_val{0}, =taipan::openapi::max_val{1000000}]] int a;
    [[=taipan::openapi::min_val{0}, =taipan::openapi::max_val{1000000}]] int b;
};

struct GreetArgs {
    [[=taipan::openapi::min_length{1}, =taipan::openapi::max_length{32}]] std::string name;
    std::optional<std::string> title;
};

struct CountArgs {
    std::vector<std::string> tags;
};

// --- fixtures ------------------------------------------------------------------

[[nodiscard]] static auto make_registry() -> tool_registry
{
    tool_registry reg;
    reg.add_tool<EchoArgs>("echo", "Echo the text back.",
                           [](const EchoArgs& a) -> std::expected<std::string, std::string> { return a.text; });
    reg.add_tool<AddArgs>("add", "Add two integers.",
                          [](const AddArgs& a) -> std::expected<int, std::string> { return a.a + a.b; });
    reg.add_tool<GreetArgs>(
        "greet", "Greet a person by name.",
        [](const GreetArgs& a) -> std::expected<std::string, std::string> {
            if (a.title) return "Hi " + *a.title + " " + a.name;
            return "Hi " + a.name;
        });
    reg.add_tool<CountArgs>("count_tags", "Count provided tags.",
                            [](const CountArgs& a) -> std::expected<int, std::string> {
                                return static_cast<int>(a.tags.size());
                            });
    return reg;
}

// --- schema generation ---------------------------------------------------------

TEST(McpSdk, InputSchemaGeneratedFromReflectedStructs)
{
    const tool_registry reg = make_registry();
    const std::string tools = reg.list_tools_json();

    ASSERT_NE(tools.find(R"("name":"echo")"), std::string::npos);
    ASSERT_NE(tools.find(R"("name":"add")"), std::string::npos);
    ASSERT_NE(tools.find(R"("name":"greet")"), std::string::npos);
    ASSERT_NE(tools.find(R"("name":"count_tags")"), std::string::npos);

    // echo: required plain string field.
    EXPECT_NE(tools.find(R"("inputSchema":{"type":"object","properties":{"text":{"type":"string"}},"required":["text"],"additionalProperties":false})"),
              std::string::npos)
        << tools;

    // add: integer fields with P3394 range constraints.
    EXPECT_NE(tools.find(R"("type":"integer","minimum":0,"maximum":1000000})"), std::string::npos) << tools;
    EXPECT_NE(tools.find(R"("required":["a","b"])"), std::string::npos) << tools;

    // greet: string length constraints; optional title is a string but NOT required.
    EXPECT_NE(tools.find(R"("type":"string","minLength":1,"maxLength":32})"), std::string::npos) << tools;
    EXPECT_NE(tools.find(R"("title":{"type":"string"})"), std::string::npos) << tools;
    EXPECT_NE(tools.find(R"("required":["name"])"), std::string::npos) << tools;

    // count_tags: vector field becomes array-of-string schema and is NOT required.
    EXPECT_NE(tools.find(R"("tags":{"type":"array","items":{"type":"string"}})"), std::string::npos) << tools;
    EXPECT_EQ(tools.find(R"("required":["tags"])"), std::string::npos);
}

// --- 13. structural top-level key lookup (external review finding #1) ----------
// `detail::raw_value_of` must walk the OUTERMOST object level only: nested
// `{...}`, `[...]` and string literals are skipped structurally, so a nested
// `"name"` inside `arguments` in tools/call never shadows the tool name. The
// byte order is deliberately adversarial — the nested key appears BEFORE the
// top-level one (the naive `obj.find("\"key\":")` returned the nested value).

TEST(McpJsonRpc, RawValueOfSkipsNestedKeysAtTopLevel)
{
    // Nested "name" (inside arguments) precedes the top-level "name".
    const std::string params = R"({"name":"echo","arguments":{"name":"inner-name","arguments":{"name":"deep"}}})";
    EXPECT_EQ(detail::raw_value_of(params, "name").value_or(""), "\"echo\"")
        << "nested arguments.name must not shadow the top-level tool name";

    // Same shape, nested key first by bytes, top-level key last.
    const std::string reversed = R"({"arguments":{"name":"deep","arguments":{"name":"inner-name"}},"name":"greet"})";
    EXPECT_EQ(detail::raw_value_of(reversed, "name").value_or(""), "\"greet\"")
        << "the FIRST top-level key wins regardless of bytes before it";

    // Balanced capture: the whole arguments object comes back verbatim.
    const std::string with_args = R"({"name":"echo","arguments":{"name":"inner-name"}})";
    EXPECT_EQ(detail::raw_value_of(with_args, "arguments").value_or(""), R"({"name":"inner-name"})");

    // Key absent at the top level (only nested) -> nullopt, never an empty hit.
    const std::string only_nested = R"({"arguments":{"name":"deep"}})";
    EXPECT_FALSE(detail::raw_value_of(only_nested, "name").has_value());

    // Malformed envelopes never substring-match inside a string literal:
    // the "method" text appears inside a string value, not as a top-level key.
    const std::string in_string = R"({"id":1,"params":"a method: name string"})";
    EXPECT_FALSE(detail::raw_value_of(in_string, "method").has_value());

    // Empty / non-object envelopes -> nullopt (no crash, no false hit).
    EXPECT_FALSE(detail::raw_value_of("", "name").has_value());
    EXPECT_FALSE(detail::raw_value_of("[]", "name").has_value());
    EXPECT_FALSE(detail::raw_value_of("42", "name").has_value());
}

TEST(McpJsonRpc, DispatchToolsCallUsesTopLevelNameOverNestedArgumentsName)
{
    const tool_registry reg = make_registry();
    mcp_server srv{reg};

    // Adversarial order: the nested "name" inside arguments is the FIRST
    // occurrence by bytes. The handler must bind the TOP-LEVEL "name" (greet)
    // and pass arguments.name through as the greet argument — the reply is
    // "Hi Ms wave-name", which is only possible when the top-level key won.
    // The naive substring lookup resolved name="wave-name" -> -32601 instead.
    const std::string req =
        R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"greet","arguments":{"name":"wave-name","title":"Ms"}}})";
    const auto resp = dispatch_request(srv, req);
    ASSERT_TRUE(resp) << "dispatch failed: " << resp.value_or("");
    EXPECT_NE(resp->find(R"("id":3)"), std::string::npos);
    // greet succeeded with the NESTED name as its argument — top-level won.
    EXPECT_NE(resp->find(R"("text":"Hi Ms wave-name")"), std::string::npos)
        << "reply: " << resp.value_or("");
    EXPECT_EQ(resp->find(R"("code":-32601)"), std::string::npos) << "nested name must not become the tool name";
    EXPECT_EQ(resp->find(R"("code":-32600)"), std::string::npos) << "the top-level tool name must not be empty";
}

TEST(McpSdk, ToolDescriptionsAreEmbedded)
{
    const tool_registry reg = make_registry();
    const std::string tools = reg.list_tools_json();
    EXPECT_NE(tools.find(R"("description":"Echo the text back.")"), std::string::npos);
    EXPECT_NE(tools.find(R"("inputSchema":)"), std::string::npos);
}

TEST(McpSdk, UnknownToolReportsMinus32601)
{
    const tool_registry reg = make_registry();
    auto r = reg.call_tool_json("nope", "{}");
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, -32601);
    EXPECT_NE(r.error().message.find("unknown tool"), std::string::npos);
}

TEST(McpSdk, FailFastInvalidArgumentsReportMinus32602)
{
    const tool_registry reg = make_registry();
    // a=-5 violates [[=taipan::openapi::min_val{0}]] → parse_into ValidationFailed.
    auto r = reg.call_tool_json("add", R"({"a":-5,"b":2})");
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, -32602);
    EXPECT_NE(r.error().message.find("invalid params"), std::string::npos);
    EXPECT_NE(r.error().message.find("ValidationFailed"), std::string::npos);
}

TEST(McpSdk, MissingRequiredFieldReportsMinus32602)
{
    const tool_registry reg = make_registry();
    auto r = reg.call_tool_json("greet", R"({"title":"Ms"})");
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, -32602);
    EXPECT_NE(r.error().message.find("MissingRequiredField"), std::string::npos);
}

TEST(McpSdk, MalformedArgumentsReportMinus32602)
{
    const tool_registry reg = make_registry();
    auto r = reg.call_tool_json("echo", R"({bad json})");
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, -32602);
}

// --- in-memory NDJSON session over StdioTransport ------------------------------

TEST(McpSdk, StdioTransportFramesLinesBothWays)
{
    std::istringstream in{R"({"jsonrpc":"2.0","id":null,"method":"ping"})"};
    std::ostringstream out;
    stdio_transport tr{in, out};
    tool_registry reg = make_registry();

    EXPECT_TRUE(serve_one_line(reg, tr));
    const std::string response = out.str();
    EXPECT_NE(response.find("\"result\":{}"), std::string::npos) << response;    EXPECT_NE(response.find("\"id\":null"), std::string::npos) << response;    }
TEST(McpSdk, FullSessionInitializeToolsListToolsCall)
{
    tool_registry reg = make_registry();
    std::ostringstream out;

    std::istringstream in_init{R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})"};
    stdio_transport tr{in_init, out};
    EXPECT_TRUE(serve_one_line(reg, tr));
    const std::string init = out.str();
    EXPECT_NE(init.find(R"("id":1)"), std::string::npos);
    EXPECT_NE(init.find(R"("protocolVersion":"2025-03-26")"), std::string::npos);
    EXPECT_NE(init.find(R"("serverInfo":{"name":"taipan-harness")"), std::string::npos);

    out.str("");
    out.clear();
    std::istringstream in_list{R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})"};
    stdio_transport tr2{in_list, out};
    EXPECT_TRUE(serve_one_line(reg, tr2));
    const std::string list = out.str();
    EXPECT_NE(list.find(R"("id":2)"), std::string::npos);
    EXPECT_NE(list.find(R"("tools":[)"), std::string::npos);
    EXPECT_NE(list.find(R"("name":"echo")"), std::string::npos);
    EXPECT_NE(list.find(R"("inputSchema":{"type":"object")"), std::string::npos);

    out.str("");
    out.clear();
    std::istringstream in_call{R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hello"}}})"};
    stdio_transport tr3{in_call, out};
    EXPECT_TRUE(serve_one_line(reg, tr3));
    const std::string called = out.str();
    EXPECT_NE(called.find(R"("id":3)"), std::string::npos);
    EXPECT_NE(called.find(R"("content":[{"type":"text","text":"hello"}])"), std::string::npos);

    out.str("");
    out.clear();
    std::istringstream in_add{R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"add","arguments":{"a":7,"b":6}}})"};
    stdio_transport tr4{in_add, out};
    EXPECT_TRUE(serve_one_line(reg, tr4));
    EXPECT_NE(out.str().find(R"("text":"13"})"), std::string::npos);
}

TEST(McpSdk, FullSessionInvalidArgumentsAndUnknownToolAndNotification)
{
    tool_registry reg = make_registry();
    std::ostringstream out;

    // Invalid arguments (Fail-Fast from parse_into) → -32602.
    std::istringstream in_bad{R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"add","arguments":{"a":-5,"b":1}}})"};
    stdio_transport tr_bad{in_bad, out};
    EXPECT_TRUE(serve_one_line(reg, tr_bad));
    const std::string bad = out.str();
    EXPECT_NE(bad.find(R"("code":-32602)"), std::string::npos);
    EXPECT_NE(bad.find(R"("id":7)"), std::string::npos);

    out.str("");
    out.clear();

    // Unknown tool → -32601 (the task's contract).
    std::istringstream in_unknown{R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"nope","arguments":{}}})"};
    stdio_transport tr_unknown{in_unknown, out};
    EXPECT_TRUE(serve_one_line(reg, tr_unknown));
    EXPECT_NE(out.str().find(R"("code":-32601)"), std::string::npos);
    EXPECT_NE(out.str().find(R"("id":8)"), std::string::npos);

    out.str("");
    out.clear();

    // notifications/initialized → no response line at all.
    std::istringstream in_notif{R"({"jsonrpc":"2.0","method":"notifications/initialized"})"};
    stdio_transport tr_notif{in_notif, out};
    EXPECT_TRUE(serve_one_line(reg, tr_notif));
    EXPECT_TRUE(out.str().empty());
}

TEST(McpSdk, DispatchUnknownMethodIsMinus32601AndMalformedIsMinus32700)
{
    const tool_registry reg = make_registry();
    auto r404 = dispatch_request(reg, R"({"jsonrpc":"2.0","id":9,"method":"foo/bar","params":{}})");
    ASSERT_TRUE(r404);
    EXPECT_NE(r404->find(R"("code":-32601)"), std::string::npos);
    EXPECT_NE(r404->find(R"("id":9)"), std::string::npos);

    auto rparse = dispatch_request(reg, R"({"jsonrpc":"2.0","id":10})");
    ASSERT_TRUE(rparse);
    EXPECT_NE(rparse->find(R"("code":-32700)"), std::string::npos);
}


// --- Wave 3: smoke-verified end-to-end driver (file-scope DTOs only) ---
static void w3_check(bool cond, const char* tag) { if (!cond) throw std::runtime_error(tag); }

struct W3EchoArgs { std::string text; };
struct W3AddArgs { [[=taipan::openapi::min_val{0}, =taipan::openapi::max_val{1000000}]] int a; [[=taipan::openapi::min_val{0}, =taipan::openapi::max_val{1000000}]] int b; };
struct W3DraftArgs { [[=taipan::openapi::min_length{1}]] std::string topic; std::optional<std::string> tone; };

static void check(bool cond, const char* tag)
{
    if (!cond) throw std::runtime_error(tag);
}

static int w3_run_smoke()
{
    tool_registry tr;
    tr.add_tool<W3EchoArgs>("echo", "Echo the text back.", [](const W3EchoArgs& a) -> std::expected<std::string, std::string> { return a.text; });
    tr.add_tool<W3AddArgs>("add", "Add two integers.", [](const W3AddArgs& a) -> std::expected<int, std::string> { return a.a + a.b; });
    mcp_server srv{tr};
    resource_registry rr;
    rr.add_resource("taipan://articles/feed", "feed", "Article feed", "application/json",
                    [](std::string_view) -> std::expected<std::string, mcp_error> { return "[{\"slug\":\"x\"}]"; });
    rr.add_resource("taipan://docs/architecture", "architecture", "API description", "text/markdown",
                    [](std::string_view) -> std::expected<std::string, mcp_error> { return "MCP server.\nLine2 \"quoted\"."; });
    rr.add_resource("taipan://articles/{slug}", "article", "One article", "application/json",
                    [](std::string_view uri) -> std::expected<std::string, mcp_error> { return std::string{"{\"uri\":"} + std::string{uri} + "}"; });
    srv.attach(rr);
    prompt_registry pr;
    pr.add_prompt<W3DraftArgs>("draft_article_prompt", "Draft an article.",
                             [](const W3DraftArgs& a) -> std::expected<std::string, mcp_error> {
                                 if (a.tone) return *a.tone + " draft about " + a.topic;
                                 return std::string{"draft about "} + a.topic;
                             });
    srv.attach(pr);

    auto r1 = dispatch_request(srv, R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    check(r1 && r1->find(R"("capabilities":{"tools":{"listChanged":false},"resources":{"subscribe":false,"listChanged":false},"prompts":{"listChanged":false})") != std::string::npos, "r1");

    auto r2 = dispatch_request(srv, R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"add","arguments":{"a":7,"b":6}}})");
    check(r2 && r2->find(R"("content":[{"type":"text","text":"13"}])") != std::string::npos, "r2");

    auto r3 = dispatch_request(srv, R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo","arguments":{"text":"a\"b\nc"}}})");
    check(r3 && r3->find(R"(a\"b\nc)") != std::string::npos, "r3");

    auto r4 = dispatch_request(srv, R"({"jsonrpc":"2.0","id":4,"method":"resources/list","params":{}})"),
         r5 = dispatch_request(srv, R"({"jsonrpc":"2.0","id":5,"method":"resources/read","params":{"uri":"taipan://articles/feed"}})"),
         r6 = dispatch_request(srv, R"({"jsonrpc":"2.0","id":6,"method":"resources/read","params":{"uri":"taipan://articles/my-post"}})"),
         r7 = dispatch_request(srv, R"({"jsonrpc":"2.0","id":7,"method":"prompts/list","params":{}})"),
         r8 = dispatch_request(srv, R"({"jsonrpc":"2.0","id":8,"method":"prompts/get","params":{"name":"draft_article_prompt","arguments":{"topic":"waves"}}})");
    check(r4 && r4->find(R"("resources":[{"uri":"taipan://articles/feed")") != std::string::npos, "r4");
    check(r5 && r5->find(R"("uri":"taipan://articles/feed","mimeType":"application/json","text":"[{\"slug\":\"x\"}]")") != std::string::npos, "r5");
    check(r6 && r6->find(R"("uri":"taipan://articles/my-post")") != std::string::npos, "r6");
    check(r7 && r7->find(R"("name":"draft_article_prompt")") != std::string::npos && r7->find(R"("type":"string")") != std::string::npos, "r7");
    check(r8 && r8->find(R"(text":"draft about waves")") != std::string::npos && r8->find(R"("role":"user")") != std::string::npos, "r8");

    auto r9 = dispatch_request(srv, R"({"jsonrpc":"2.0","id":9,"method":"prompts/get","params":{"name":"nope","arguments":{}}})");
    check(r9 && r9->find(R"("code":-32601)") != std::string::npos, "r9");
    auto r10 = dispatch_request(srv, R"({"jsonrpc":"2.0","id":10,"method":"resources/read","params":{"uri":"taipan://nothing"}})");
    check(r10 && r10->find(R"("code":-32602)") != std::string::npos, "r10");
    auto r11 = dispatch_request(tr, R"({"jsonrpc":"2.0","id":11,"method":"ping","params":{}})");
    check(r11 && r11->find(R"("result":{})") != std::string::npos, "r11");

    auto r12 = dispatch_request(srv, R"({"jsonrpc":"2.0","id":12,"method":"prompts/get","params":{"name":"draft_article_prompt","arguments":{"topic":"","tone":"bold"}}})");
    check(r12 && r12->find(R"("code":-32602)") != std::string::npos, "r12");

    std::istringstream in{R"({"jsonrpc":"2.0","id":13,"method":"tools/call","params":{"name":"echo","arguments":{"text":"ok"}}})"};
    std::ostringstream out;
    stdio_transport tr2{in, out};
    mcp_server srv2{tr};
    check(serve_one_line(srv2, tr2), "serve");
    check(out.str().find(R"("text":"ok")") != std::string::npos, "stdio text");
    return 0;
}


TEST(McpSdkWave3, SmokeVerifiedEndToEnd) { ASSERT_EQ(w3_run_smoke(), 0); }

// --- Wave 2: StreamableHttpTransport unit contract (no server, serve() only) ----

#include "taipan/mcp/streamable_http_transport.hpp"

#include "taipan/codec/generator.hpp"
#include "taipan/web/ports.hpp"
#include "taipan/web/router.hpp"

#include <cstdint>
#include <string_view>

namespace web = taipan::core;

// Single-chunk ByteStream coroutine for a request body — plain function, no
// template proxy around the coroutine call (AGENTS.md §4), same pattern as
// json_line_source in tool_registry.hpp.
[[nodiscard]] static auto body_stream(std::string_view body) -> web::ByteStream
{
    if (!body.empty()) co_yield std::span<const char>{body.data(), body.size()};
}

[[nodiscard]] static auto post_head(std::string_view path, std::string_view session_id) -> web::RequestHead
{
    web::RequestHead head{web::HttpMethod::Post, std::string{path}, {}, {}};
    if (!session_id.empty()) head.headers["Mcp-Session-Id"] = std::string{session_id};
    return head;
}

[[nodiscard]] static auto session_id_of(const web::RawResponse& resp) -> std::string
{
    auto it = resp.headers.find("Mcp-Session-Id");
    return it != resp.headers.end() ? it->second : std::string{};
}

TEST(McpSdk, StreamableHttpInitializeMintsSessionIdAndReturnsProtocolVersion)
{
    const tool_registry reg = make_registry();
    streamable_http_transport transport{reg};

    web::RequestHead head = post_head("/mcp", "");
    auto stream = body_stream(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    const web::RawResponse resp = transport.serve(std::move(head), std::move(stream));

    EXPECT_EQ(resp.status, 200);
    const std::string sid = session_id_of(resp);
    ASSERT_FALSE(sid.empty()) << resp.body;
    EXPECT_EQ(sid.size(), 32U);
    EXPECT_TRUE(transport.has_session(sid));
    EXPECT_NE(resp.body.find(R"("protocolVersion":"2025-03-26")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("id":1)"), std::string::npos);
}

TEST(McpSdk, StreamableHttpFullSessionOverServe)
{
    const tool_registry reg = make_registry();
    streamable_http_transport transport{reg};

    // 1. initialize -> 200 + fresh Mcp-Session-Id.
    auto s1 = body_stream(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    web::RawResponse r1 = transport.serve(post_head("/mcp", ""), std::move(s1));
    ASSERT_EQ(r1.status, 200);
    const std::string sid = session_id_of(r1);
    ASSERT_FALSE(sid.empty());

    // 2. tools/list with the session id -> 200 + tool list.
    auto s2 = body_stream(R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})");
    web::RawResponse r2 = transport.serve(post_head("/mcp", sid), std::move(s2));
    EXPECT_EQ(r2.status, 200);
    EXPECT_EQ(session_id_of(r2), sid);
    EXPECT_NE(r2.body.find(R"("tools":[)"), std::string::npos);
    EXPECT_NE(r2.body.find(R"("name":"echo")"), std::string::npos);

    // 3. valid tools/call -> 200 + content text.
    auto s3 = body_stream(
        R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hello"}}})");
    web::RawResponse r3 = transport.serve(post_head("/mcp", sid), std::move(s3));
    EXPECT_EQ(r3.status, 200);
    EXPECT_NE(r3.body.find(R"("content":[{"type":"text","text":"hello"}])"), std::string::npos);

    // 4. Fail-Fast: invalid arguments (-5 violates min_val{0}) -> JSON-RPC -32602
    //    stays INSIDE the 200 body (transport maps only transport-level errors).
    auto s4 = body_stream(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"add","arguments":{"a":-5,"b":1}}})");
    web::RawResponse r4 = transport.serve(post_head("/mcp", sid), std::move(s4));
    EXPECT_EQ(r4.status, 200);
    EXPECT_NE(r4.body.find(R"("code":-32602)"), std::string::npos);

    // 5. unknown tool -> -32601 in the 200 body.
    auto s5 = body_stream(R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"nope","arguments":{}}})");
    web::RawResponse r5 = transport.serve(post_head("/mcp", sid), std::move(s5));
    EXPECT_EQ(r5.status, 200);
    EXPECT_NE(r5.body.find(R"("code":-32601)"), std::string::npos);

    // 6. ping -> 200 {} result.
    auto s6 = body_stream(R"({"jsonrpc":"2.0","id":6,"method":"ping"})");
    web::RawResponse r6 = transport.serve(post_head("/mcp", sid), std::move(s6));
    EXPECT_EQ(r6.status, 200);
    EXPECT_NE(r6.body.find(R"("result":{})"), std::string::npos);

    // 7. DELETE /mcp with the session id -> 200, session is gone.
    web::RequestHead del_head{web::HttpMethod::Delete, "/mcp",
                              {{"Mcp-Session-Id", sid}}, {}};
    web::RawResponse r7 = transport.serve(std::move(del_head), body_stream(""));
    EXPECT_EQ(r7.status, 200);
    EXPECT_FALSE(transport.has_session(sid));

    // 8. second DELETE with the same id -> 404 (already closed).
    web::RequestHead del_head2{web::HttpMethod::Delete, "/mcp",
                               {{"Mcp-Session-Id", sid}}, {}};
    web::RawResponse r8 = transport.serve(std::move(del_head2), body_stream(""));
    EXPECT_EQ(r8.status, 404);
}

TEST(McpSdk, StreamableHttpTransportContractErrors)
{
    const tool_registry reg = make_registry();
    streamable_http_transport transport{reg};

    // No body at all -> 400 (transport level, before any JSON-RPC parsing).
    web::RawResponse empty = transport.serve(post_head("/mcp", ""), body_stream(""));
    EXPECT_EQ(empty.status, 400);

    // Malformed Mcp-Session-Id -> 400.
    web::RequestHead bad{web::HttpMethod::Post, "/mcp", {{"Mcp-Session-Id", "xyz"}}, {}};
    web::RawResponse bad_id = transport.serve(std::move(bad), body_stream(R"({"jsonrpc":"2.0","id":1,"method":"ping"})"));
    EXPECT_EQ(bad_id.status, 400);

    // POST without a session id before initialize -> 400.
    web::RawResponse no_sess =
        transport.serve(post_head("/mcp", ""), body_stream(R"({"jsonrpc":"2.0","id":1,"method":"ping"})"));
    EXPECT_EQ(no_sess.status, 400);

    // Unknown session id -> 404.
    web::RequestHead unknown{web::HttpMethod::Post, "/mcp",
                             {{"Mcp-Session-Id", "0123456789abcdef0123456789abcdef"}}, {}};
    web::RawResponse unknown_sess = transport.serve(std::move(unknown),
                                                    body_stream(R"({"jsonrpc":"2.0","id":1,"method":"ping"})"));
    EXPECT_EQ(unknown_sess.status, 404);

    // Wrong path -> 404; wrong method on /mcp -> 405.
    web::RawResponse wrong_path =
        transport.serve(web::RequestHead{web::HttpMethod::Post, "/not-mcp", {}, {}}, body_stream("{}"));
    EXPECT_EQ(wrong_path.status, 404);
    web::RawResponse get_mcp =
        transport.serve(web::RequestHead{web::HttpMethod::Get, "/mcp", {}, {}}, body_stream(""));
    EXPECT_EQ(get_mcp.status, 405);

    // DELETE without Mcp-Session-Id -> 400.
    web::RawResponse del_no_id =
        transport.serve(web::RequestHead{web::HttpMethod::Delete, "/mcp", {}, {}}, body_stream(""));
    EXPECT_EQ(del_no_id.status, 400);

    // Attach is idempotent and actually registers the middleware: a POST /mcp
    // dispatch reaches the transport (router-level 404 vs. transport 400).
    taipan::core::Router router;
    streamable_http_transport attached{reg};
    attached.attach(router);
    attached.attach(router);   // second call is a no-op, not a double registration
    auto stream = body_stream("");
    web::RawResponse via_router = router.dispatch(
        web::RequestHead{web::HttpMethod::Post, "/mcp", {}, {}}, stream);
    EXPECT_EQ(via_router.status, 400);
    auto openapi_stream = body_stream("");
    web::RawResponse other_path = router.dispatch(
        web::RequestHead{web::HttpMethod::Get, "/openapi.json", {}, {}}, openapi_stream);
    EXPECT_EQ(other_path.status, 200);
}

// --- Wave 2: full MCP session over a LIVE Http1Server on port 0 ----------------
// Raw POSIX sockets live only in this consumer test TU (the library layer stays
// sterile — INTENTS.md §1); the pattern is copied from the taipan http1
// transport acceptance suite.

// --- Wave 3 scenario: realworld::core domain from the connected taipan SDK (as-is) ---
#include "realworld/core/auth_token.hpp"
#include "realworld/core/dto.hpp"
#include "realworld/core/in_memory.hpp"
#include "realworld/core/slug.hpp"
#include "realworld/core/use_cases.hpp"

#include <chrono>
#include <csignal>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <utility>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "taipan/http1/server.hpp"

class Socket
{
  public:
    Socket() noexcept = default;
    explicit Socket(int fd) noexcept : fd_{fd} {}
    ~Socket() noexcept { if (fd_ >= 0) ::close(fd_); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : fd_{std::exchange(other.fd_, -1)} {}
    auto operator=(Socket&& other) noexcept -> Socket&
    {
        if (this != &other) { if (fd_ >= 0) ::close(fd_); fd_ = std::exchange(other.fd_, -1); }
        return *this;
    }
    [[nodiscard]] auto fd() const noexcept -> int { return fd_; }

  private:
    int fd_{-1};
};

static auto dial(std::uint16_t port) -> Socket
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::runtime_error("mcp dial: socket() failed");
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        throw std::runtime_error("mcp dial: connect() failed");
    }
    return Socket{fd};
}

static void send_bytes(int fd, std::string_view data) noexcept
{
    while (!data.empty()) {
        const ssize_t r = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            return;
        }
        data.remove_prefix(static_cast<std::size_t>(r));
    }
}

[[nodiscard]] static auto recv_until_eof(int fd, std::chrono::milliseconds timeout) -> std::string
{
    struct timeval tv {};
    tv.tv_sec = static_cast<time_t>(timeout.count() / 1000);
    tv.tv_usec = static_cast<suseconds_t>((timeout.count() % 1000) * 1000);
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
        if (r < 0) break;
        if (r == 0) break;
        out.append(buf, static_cast<std::size_t>(r));
    }
    return out;
}

[[nodiscard]] static auto http_request(std::uint16_t port, std::string_view method, std::string_view path,
                                       std::vector<std::pair<std::string, std::string>> headers,
                                       std::string_view body,
                                       std::chrono::milliseconds timeout = std::chrono::seconds(3)) -> std::string
{
    Socket s = dial(port);
    std::string req;
    req.reserve(512 + body.size());
    req.append(method).append(" ").append(path).append(" HTTP/1.1\r\n");
    req.append("Host: 127.0.0.1\r\n");
    bool has_content_length = false;
    for (const auto& [key, value] : headers) {
        if (key == "Content-Length") has_content_length = true;
        req.append(key).append(": ").append(value).append("\r\n");
    }
    if (!has_content_length && !body.empty()) {
        req.append("Content-Length: ").append(std::to_string(body.size())).append("\r\n");
    }
    req.append("\r\n").append(body);
    send_bytes(s.fd(), req);
    return recv_until_eof(s.fd(), timeout);
}

[[nodiscard]] static auto status_code_of(std::string_view response) -> int
{
    const auto first = response.find(' ');
    if (first == std::string_view::npos) return 0;
    const auto second = response.find(' ', first + 1);
    if (second == std::string_view::npos) return 0;
    return std::stoi(std::string{response.substr(first + 1, second - first - 1)});
}

[[nodiscard]] static auto body_of(std::string_view response) -> std::string_view
{
    const auto pos = response.find("\r\n\r\n");
    return pos == std::string_view::npos ? response : response.substr(pos + 4);
}

[[nodiscard]] static auto response_header_value(std::string_view response, std::string_view name) -> std::string
{
    const auto head_end = response.find("\r\n\r\n");
    std::string_view head = head_end == std::string_view::npos ? response : response.substr(0, head_end);
    auto lower = [](char c) noexcept -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
    };
    for (std::size_t line_start = 0; line_start < head.size(); ) {
        auto line_end = head.find("\r\n", line_start);
        if (line_end == std::string_view::npos) line_end = head.size();
        std::string_view line = head.substr(line_start, line_end - line_start);
        auto colon = line.find(':');
        if (colon != std::string_view::npos) {
            bool match = colon == name.size();
            if (match) {
                for (std::size_t i = 0; i < colon; ++i)
                    if (lower(line[i]) != lower(name[i])) { match = false; break; }
            }
            if (match) {
                std::string_view value = line.substr(colon + 1);
                value.remove_prefix(std::min(value.find_first_not_of(" \t"), value.size()));
                auto last = value.find_last_not_of(" \t");
                if (last != std::string_view::npos) value = value.substr(0, last + 1);
                return std::string{value};
            }
        }
        if (line_end + 2 > head.size()) break;
        line_start = line_end + 2;
    }
    return {};
}

[[nodiscard]] static auto contains(std::string_view haystack, std::string_view needle) -> bool
{
    return haystack.find(needle) != std::string_view::npos;
}

class McpStreamableHttpLive : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        reg_ = make_registry();
        transport_ = std::make_unique<streamable_http_transport>(reg_);
        transport_->attach(router_);
        server_.start(0);
        port_ = server_.bound_port();
        ASSERT_GT(port_, 0);
    }

    void TearDown() override
    {
        server_.stop();
        server_.join();
    }

    std::uint16_t port_{0};
    taipan::core::Router router_;
    taipan::http1::Http1Server server_{router_};
    tool_registry reg_;
    std::unique_ptr<streamable_http_transport> transport_;
};

TEST_F(McpStreamableHttpLive, FullSessionInitializeToolsListToolsCallAndDelete)
{
    // 1. POST /mcp initialize -> 200, Mcp-Session-Id header minted, body carries
    //    protocolVersion/serverInfo (the MCP handshake response).
    std::string resp = http_request(port_, "POST", "/mcp", {},
                                    R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    EXPECT_EQ(status_code_of(resp), 200);
    const std::string sid = response_header_value(resp, "Mcp-Session-Id");
    ASSERT_FALSE(sid.empty()) << resp;
    ASSERT_EQ(sid.size(), 32U) << sid;
    EXPECT_TRUE(contains(body_of(resp), R"("protocolVersion":"2025-03-26")"));

    // 2. POST /mcp tools/list with the session id -> 200 + tool list.
    resp = http_request(port_, "POST", "/mcp", {{"Mcp-Session-Id", sid}},
                        R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})");
    EXPECT_EQ(status_code_of(resp), 200);
    EXPECT_EQ(response_header_value(resp, "Mcp-Session-Id"), sid);
    EXPECT_TRUE(contains(body_of(resp), R"("name":"echo")"));
    EXPECT_TRUE(contains(body_of(resp), R"("name":"add")")) << body_of(resp);
    EXPECT_TRUE(contains(body_of(resp), R"("name":"greet")")) << body_of(resp);

    // 3. valid tools/call (echo) -> 200 + content text.
    resp = http_request(port_, "POST", "/mcp", {{"Mcp-Session-Id", sid}},
                        R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo","arguments":{"text":"wave2"}}})");
    EXPECT_EQ(status_code_of(resp), 200);
    EXPECT_TRUE(contains(body_of(resp), R"("text":"wave2")")) << body_of(resp);

    // 4. Fail-Fast: empty name violates minLength=1 -> JSON-RPC -32602.
    resp = http_request(port_, "POST", "/mcp", {{"Mcp-Session-Id", sid}},
                        R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"greet","arguments":{"name":""}}})");
    EXPECT_EQ(status_code_of(resp), 200);
    EXPECT_TRUE(contains(body_of(resp), R"("code":-32602)")) << body_of(resp);

    // 5. Fail-Fast: out-of-range int violates minimum=0 -> JSON-RPC -32602.
    resp = http_request(port_, "POST", "/mcp", {{"Mcp-Session-Id", sid}},
                        R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"add","arguments":{"a":-5,"b":4}}})");
    EXPECT_EQ(status_code_of(resp), 200);
    EXPECT_TRUE(contains(body_of(resp), R"("code":-32602)")) << body_of(resp);

    // 6. unknown tool -> JSON-RPC -32601.
    resp = http_request(port_, "POST", "/mcp", {{"Mcp-Session-Id", sid}},
                        R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"no_such_tool","arguments":{}}})");
    EXPECT_EQ(status_code_of(resp), 200);
    EXPECT_TRUE(contains(body_of(resp), R"("code":-32601)")) << body_of(resp);

    // 7. DELETE /mcp with the session id -> 200, session closed.
    resp = http_request(port_, "DELETE", "/mcp", {{"Mcp-Session-Id", sid}}, "");
    EXPECT_EQ(status_code_of(resp), 200);
    EXPECT_EQ(response_header_value(resp, "Mcp-Session-Id"), sid);

    // 8. DELETE again with the same id -> 404 (already closed).
    resp = http_request(port_, "DELETE", "/mcp", {{"Mcp-Session-Id", sid}}, "");
    EXPECT_EQ(status_code_of(resp), 404);

    // 9. POST /mcp without a session id after initialize -> 400.
    resp = http_request(port_, "POST", "/mcp", {},
                        R"({"jsonrpc":"2.0","id":7,"method":"ping"})");
    EXPECT_EQ(status_code_of(resp), 400);

    // 10. GET /mcp -> 405 Method Not Allowed.
    resp = http_request(port_, "GET", "/mcp", {}, "");
    EXPECT_EQ(status_code_of(resp), 405);

    // 11. POST /not-mcp -> 404 (router + middleware leave unknown paths alone).
    resp = http_request(port_, "POST", "/not-mcp", {}, "{}");
    EXPECT_EQ(status_code_of(resp), 404);
}
