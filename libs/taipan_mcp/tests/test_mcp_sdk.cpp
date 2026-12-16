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
    EXPECT_NE(out.str().find(R"("text":13})"), std::string::npos);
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
    auto r404 = dispatch_request(reg, R"({"jsonrpc":"2.0","id":9,"method":"resources/list","params":{}})");
    ASSERT_TRUE(r404);
    EXPECT_NE(r404->find(R"("code":-32601)"), std::string::npos);
    EXPECT_NE(r404->find(R"("id":9)"), std::string::npos);

    auto rparse = dispatch_request(reg, R"({"jsonrpc":"2.0","id":10})");
    ASSERT_TRUE(rparse);
    EXPECT_NE(rparse->find(R"("code":-32700)"), std::string::npos);
}
