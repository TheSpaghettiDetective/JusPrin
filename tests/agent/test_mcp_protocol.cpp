#include <catch2/catch_all.hpp>
#include "slic3r/GUI/JusPrin/Agent/ToolResults.hpp"
#include "slic3r/GUI/JusPrin/Mcp/McpProtocol.hpp"
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>

using namespace Slic3r::GUI::JusPrin;
using nlohmann::json;

namespace {
Mcp::HttpRequest fixture(std::string method = "tools/list", json params = json::object())
{
    params["_meta"] = {{"io.modelcontextprotocol/protocolVersion", Mcp::kProtocolVersion},
                       {"io.modelcontextprotocol/clientCapabilities", json::object()}};
    Mcp::HttpRequest http;
    http.headers = {{"content-type", "application/json"},
                    {"accept", "application/json, text/event-stream"},
                    {"mcp-protocol-version", Mcp::kProtocolVersion}, {"mcp-method", method}};
    if (params.contains("name")) http.headers["mcp-name"] = params["name"].get<std::string>();
    http.body = json{{"jsonrpc", "2.0"}, {"id", "request-1"}, {"method", method}, {"params", params}}.dump();
    return http;
}
Mcp::ParsedRequest parse(const Mcp::HttpRequest& http)
{
    return Mcp::parse_request(http, "http://127.0.0.1:12345");
}
}

TEST_CASE("MCP validates HTTP security before dispatch", "[mcp][protocol]")
{
    auto http = fixture();
    CHECK(parse(http).request.has_value()); // clientInfo is optional in 2026-07-28
    SECTION("no authentication required") { CHECK_FALSE(http.headers.count("authorization")); CHECK(parse(http).request.has_value()); }
    SECTION("foreign origin") { http.headers["origin"] = "https://evil.example"; CHECK(parse(http).error.status == 403); }
    SECTION("null origin") { http.headers["origin"] = "null"; CHECK(parse(http).error.status == 403); }
    SECTION("allowed origin") { http.headers["origin"] = "http://127.0.0.1:12345"; CHECK(parse(http).request.has_value()); }
    SECTION("GET") { http.method = "GET"; CHECK(parse(http).error.status == 405); }
    SECTION("DELETE") { http.method = "DELETE"; CHECK(parse(http).error.status == 405); }
    SECTION("wrong path") { http.target = "/other"; CHECK(parse(http).error.status == 404); }
    SECTION("wrong media type") { http.headers["content-type"] = "text/plain"; CHECK(parse(http).error.status == 415); }
    SECTION("media type case and parameters") { http.headers["content-type"] = "Application/JSON; charset=UTF-8"; CHECK(parse(http).request.has_value()); }
    SECTION("accept both types") { http.headers["accept"] = "application/json"; CHECK(parse(http).error.status == 406); }
    SECTION("weighted accept") { http.headers["accept"] = "application/json;q=0.5, text/event-stream;q=1"; CHECK(parse(http).request.has_value()); }
    SECTION("unacceptable stream") { http.headers["accept"] = "application/json, text/event-stream;q=0"; CHECK(parse(http).error.status == 406); }
    SECTION("oversized") { http.body.assign(Mcp::kBodyLimit + 1, 'x'); CHECK(parse(http).error.status == 413); }
}

TEST_CASE("MCP rejects malformed envelopes metadata and mismatched headers", "[mcp][protocol]")
{
    auto http = fixture();
    int expected = -32602;
    const int scenario = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11);
    CAPTURE(scenario);
    if (scenario == 0) { http.body = "{"; expected = -32700; }
    if (scenario == 1) { http.body = "[]"; expected = -32600; }
    if (scenario == 2) { auto body = json::parse(http.body); body["id"] = nullptr; http.body = body.dump(); expected = -32600; }
    if (scenario == 3) { auto body = json::parse(http.body); body["params"]["_meta"].erase("io.modelcontextprotocol/clientCapabilities"); http.body = body.dump(); }
    if (scenario == 4) { auto body = json::parse(http.body); body["params"]["_meta"].erase("io.modelcontextprotocol/protocolVersion"); http.body = body.dump(); }
    if (scenario == 5) { auto body = json::parse(http.body); body["params"]["_meta"]["progressToken"] = false; http.body = body.dump(); }
    if (scenario == 6) { http.headers.erase("mcp-protocol-version"); expected = -32020; }
    if (scenario == 7) { http.headers["mcp-protocol-version"] = "2025-11-25"; expected = -32020; }
    if (scenario == 8) { http.headers["mcp-method"] = "tools/call"; expected = -32020; }
    if (scenario == 9) { http = fixture("initialize"); expected = -32601; }
    if (scenario == 10) {
        auto body = json::parse(http.body);
        body["params"]["_meta"]["io.modelcontextprotocol/protocolVersion"] = "2025-11-25";
        http.body = body.dump(); http.headers["mcp-protocol-version"] = "2025-11-25"; expected = -32022;
    }
    if (scenario == 11) {
        json nested = json::object();
        for (unsigned i = 0; i < 40; ++i) nested = json{{"nested", nested}};
        http.body = nested.dump(); expected = -32600;
    }
    auto parsed = parse(http);
    REQUIRE_FALSE(parsed.request.has_value());
    CHECK(parsed.error.body["error"]["code"] == expected);
}

TEST_CASE("MCP names the one thing wrong with an envelope", "[mcp][protocol]")
{
    const auto said = [](const std::function<void(Mcp::HttpRequest&, json&)>& change, std::string method = "tools/list",
                         json params = json::object()) {
        auto http = fixture(std::move(method), std::move(params));
        json body = json::parse(http.body);
        change(http, body);
        http.body = body.dump();
        const auto parsed = parse(http);
        REQUIRE_FALSE(parsed.request.has_value());
        return parsed.error.body["error"]["message"].get<std::string>();
    };
    CHECK(said([](auto&, json& body) { body["jsonrpc"] = "1.0"; }) == "jsonrpc must be \"2.0\".");
    CHECK(said([](auto&, json& body) { body["id"] = nullptr; }) == "The request's id must be a string or integer.");
    CHECK(said([](auto&, json& body) { body.erase("method"); }) == "The request's method must be a string.");
    CHECK(said([](auto&, json& body) { body["result"] = 1; }).find("not a response") != std::string::npos);
    CHECK(said([](auto& http, json&) { http.headers.erase("mcp-method"); }).find("Mcp-Method header is missing") != std::string::npos);
    CHECK(said([](auto& http, json&) { http.headers["mcp-method"] = "tools/call"; }) == "The Mcp-Method header does not match the request's method.");
    CHECK(said([](auto& http, json&) { http.headers.erase("mcp-protocol-version"); }) ==
          "The MCP-Protocol-Version header is missing. Supported protocol: 2026-07-28.");
    CHECK(said([](auto&, json& body) { body["params"].erase("_meta"); }) == "The request's params must hold an object named _meta.");
    CHECK(said([](auto&, json& body) { body["params"]["_meta"].erase("io.modelcontextprotocol/protocolVersion"); }).find("protocolVersion, a string") != std::string::npos);
    CHECK(said([](auto&, json& body) { body["params"]["_meta"].erase("io.modelcontextprotocol/clientCapabilities"); }).find("clientCapabilities, an object") != std::string::npos);
    const json tool{{"name", "workspace_inspect"}, {"arguments", json::object()}};
    CHECK(said([](auto& http, json&) { http.headers.erase("mcp-name"); }, "tools/call", tool).find("Mcp-Name header is missing") != std::string::npos);
    CHECK(said([](auto& http, json&) { http.headers["mcp-name"] = "=?base64?not!base64?="; }, "tools/call", tool).find("neither plain text") != std::string::npos);
    CHECK(said([](auto& http, json&) { http.headers["mcp-name"] = "slice_start"; }, "tools/call", tool) == "The Mcp-Name header does not match the tool's name.");
}

TEST_CASE("MCP reads the client's name for the change log", "[mcp][protocol]")
{
    const auto named = [](json info) { return Mcp::mcp_client_name({{"_meta", {{"io.modelcontextprotocol/clientInfo", info}}}}); };
    CHECK(named({{"name", "claude-code"}, {"title", "Claude Code"}, {"version", "2.1"}}) == "Claude Code");
    CHECK(named({{"name", "codex-mcp-client"}, {"version", "1"}}) == "codex-mcp-client");
    CHECK(named({{"name", "  cursor\n "}, {"title", "  "}, {"version", "1"}}) == "cursor");
    CHECK(named({{"name", "x"}, {"title", 7}, {"version", "1"}}) == "x");
    CHECK(Mcp::mcp_client_name(json::object()).empty());
    CHECK(Mcp::mcp_client_name({{"_meta", json::object()}}).empty());
    // Capped on a whole character: 47 ASCII bytes and a three-byte character
    // that would end past the cap.
    const std::string long_name = std::string(47, 'a') + "\xe6\x89\x93" + "tail";
    CHECK(named({{"name", long_name}, {"version", "1"}}) == std::string(47, 'a'));
    CHECK(named({{"name", std::string(80, 'b')}, {"version", "1"}}).size() == Mcp::kClientNameLimit);
}

TEST_CASE("MCP decodes mirrored name headers before comparison", "[mcp][protocol]")
{
    auto http = fixture("tools/call", {{"name", "workspace_inspect"}, {"arguments", json::object()}});
    http.headers["mcp-name"] = "=?base64?d29ya3NwYWNlX2luc3BlY3Q=?=";
    CHECK(parse(http).request.has_value());
    http.headers["mcp-name"] = "=?base64?not!base64?=";
    CHECK(parse(http).error.body["error"]["code"] == -32020);
    http.headers.erase("mcp-name");
    CHECK(parse(http).error.body["error"]["code"] == -32020);
}

TEST_CASE("MCP base64 names require canonical padding and unused bits", "[mcp][protocol]")
{
    const auto pair = GENERATE(std::make_pair("a", "YQ=="), std::make_pair("ab", "YWI="),
                               std::make_pair("abc", "YWJj"), std::make_pair("abcd", "YWJjZA=="));
    auto http = fixture("tools/call", {{"name", pair.first}});
    http.headers["mcp-name"] = std::string("=?base64?") + pair.second + "?=";
    CHECK(parse(http).request.has_value());
    const auto invalid = GENERATE("YR==", "YWJ=", "YQ=A", "Y===", "=Q==", "YQ==YQ==", "YQ=", "Y Q=", "YQ\n=", "");
    http.headers["mcp-name"] = std::string("=?base64?") + invalid + "?=";
    CHECK_FALSE(parse(http).request.has_value());
}

TEST_CASE("MCP discovery and paged catalog are registry projections", "[mcp][registry]")
{
    const auto request = *parse(fixture()).request;
    auto discovered = Mcp::discovery(request).body;
    CHECK(discovered["result"]["resultType"] == "complete");
    CHECK(discovered["result"]["supportedVersions"] == json::array({Mcp::kProtocolVersion}));
    CHECK(discovered["result"]["capabilities"] == json{{"tools", {{"listChanged", false}}}});
    CHECK(discovered["result"]["ttlMs"] == 0);
    CHECK(discovered["result"]["cacheScope"] == "private");
    auto page_request = request;
    std::size_t count = 0;
    const auto definitions = Agent::ToolRegistry::instance().exposed(Agent::ToolExposure::Mcp);
    do {
        auto response = Mcp::list_tools(page_request, 1).body;
        CHECK(response["result"]["ttlMs"] == 0);
        CHECK(response["result"]["cacheScope"] == "private");
        REQUIRE(response["result"]["tools"].size() == 1);
        auto tool = response["result"]["tools"][0];
        const Agent::ToolDefinition& canonical = definitions.at(count++);
        CHECK(tool["name"] == canonical.name);
        CHECK(tool["inputSchema"] == canonical.input_schema);
        // The output schema is an internal check, not a catalog field.
        CHECK_FALSE(tool.contains("outputSchema"));
        CHECK(tool["annotations"]["readOnlyHint"] == (canonical.action_class == Agent::ActionClass::ReadOnly));
        if (!response["result"].contains("nextCursor")) break;
        page_request.params["cursor"] = response["result"]["nextCursor"];
    } while (count < 64);
    CHECK(count == definitions.size());
    page_request.params["cursor"] = "bogus";
    CHECK(Mcp::list_tools(page_request).body["error"]["code"] == -32602);
}

TEST_CASE("MCP terminal results preserve structured content and error identity", "[mcp][protocol]")
{
    Agent::ToolActivity activity;
    activity.tool = "workspace_inspect";
    activity.action_id = "a-1";
    activity.state = Agent::ToolState::Succeeded;
    Workspace::WorkspaceSnapshot snapshot;
    snapshot.session = Workspace::ProjectSessionId(7);
    snapshot.revision = 4;
    activity.result_json = Agent::workspace_inspection(snapshot).dump();
    auto result = Mcp::activity_result(activity, snapshot);
    CHECK_FALSE(result["isError"].get<bool>());
    CHECK(json::parse(result["content"][0]["text"].get<std::string>()) == result["structuredContent"]);
    activity.state = Agent::ToolState::Cancelled;
    CHECK(Mcp::activity_result(activity, snapshot)["structuredContent"]["error"]["code"] == "cancelled");
    // A failure reaches the client with the in-app agent's own code and
    // details: no code means "JusPrin is closed" unless it is that.
    activity.state = Agent::ToolState::Failed;
    activity.error = Agent::ToolError{"busy", "The app is busy with another job. Try again when it finishes."};
    auto busy = Mcp::activity_result(activity, snapshot)["structuredContent"]["error"];
    CHECK(busy["code"] == "busy");
    CHECK(busy["message"] == activity.error->message);
    activity.error = Agent::ToolError{"stale_workspace", "Changed",
                                      R"({"expectedSessionId":"3","expectedRevision":2,"currentSessionId":"7","currentRevision":4})"};
    auto stale = Mcp::activity_result(activity, snapshot)["structuredContent"]["error"];
    CHECK(stale["code"] == "stale_workspace");
    CHECK(stale["details"]["expectedSessionId"] == "3");
    CHECK(stale["details"]["currentRevision"] == 4);
    activity.error.reset();
    CHECK_THROWS_AS(Mcp::activity_result(activity, snapshot), std::logic_error);
    CHECK(Mcp::sse_event({{"id", 1}}) == "event: message\ndata: {\"id\":1}\n\n");
}

TEST_CASE("the MCP catalog's advertised size is recorded", "[mcp][protocol][budget]")
{
    Mcp::Request request;
    request.id     = 1;
    request.method = "tools/list";
    // Every page: a client loads the whole catalog.
    json listed = json::array();
    for (;;) {
        const json page = Mcp::list_tools(request).body["result"];
        for (const json& tool : page["tools"])
            listed.push_back(tool);
        if (!page.contains("nextCursor"))
            break;
        request.params["cursor"] = page["nextCursor"];
    }
    // The same measurement the offline helper prints, kept where a change to
    // a schema shows up as a number rather than as a surprise in a client.
    // The byte bound is a tripwire, not the budget: the guide's load decision
    // rests on the measured tokens, and the journey catalog passed 32 KB at M5.
    WARN("MCP tool definitions: " << listed.size() << ", " << listed.dump().size() << " bytes");
    CHECK(listed.size() <= 40);
    CHECK(listed.dump().size() <= 48 * 1024);
    for (const json& tool : listed)
        CHECK_FALSE(tool.contains("outputSchema"));
}

TEST_CASE("an image result is projected as an MCP image block beside the structured result", "[mcp][protocol][image]")
{
    Agent::ToolActivity activity;
    activity.action_id   = "t-1";
    activity.tool        = "workspace_inspect";
    activity.state       = Agent::ToolState::Succeeded;
    activity.result_json = Agent::workspace_inspection(Workspace::WorkspaceSnapshot{}).dump();
    activity.image       = std::make_shared<Agent::ToolImage>(Agent::ToolImage{"image/png", "iVBORw0KGgo=", 2, 1});
    const json result = Mcp::activity_result(activity, Workspace::WorkspaceSnapshot{});
    REQUIRE(result["content"].size() == 2);
    CHECK(result["content"][0]["type"] == "text");
    CHECK(result["content"][1] == json{{"type", "image"}, {"data", "iVBORw0KGgo="}, {"mimeType", "image/png"}});
    CHECK(result.contains("structuredContent"));
}
