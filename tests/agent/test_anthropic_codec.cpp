// Anthropic's Messages API wire format: what an agent built from the
// anthropic profile puts in a request, and what it makes of the stream. The
// turn loop's own rules are test_provider_agent.cpp's; that the two codecs
// drive the loop alike is test_provider_conformance.cpp's.

#include <catch2/catch_all.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "kept_turn.hpp"
#include "slic3r/GUI/JusPrin/Agent/AnthropicCodec.hpp"
#include "slic3r/GUI/JusPrin/Agent/ProviderFactory.hpp"
#include "slic3r/GUI/JusPrin/Agent/RecordConversion.hpp"
#include "slic3r/GUI/JusPrin/Agent/ToolRegistry.hpp"
#include "slic3r/GUI/JusPrin/PrinterSetup/PrinterConversation.hpp"
#include "project_chat_tools.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <functional>
#include <iterator>
#include <set>

using namespace Slic3r::GUI::JusPrin::Agent;
namespace Workspace = Slic3r::GUI::JusPrin::Workspace;
using nlohmann::json;

namespace {

class FakeTransport final : public IAgentHttpTransport
{
public:
    bool post(AgentHttpRequest request, EventFn event) override
    {
        requests.push_back(std::move(request));
        callbacks.push_back(std::move(event));
        return true;
    }
    void cancel() override {}

    void data(std::string value) { callbacks.back()(AgentHttpEvent{AgentHttpEvent::Kind::Data, std::move(value), {}, 0}); }
    // A refusal as the transport delivers one: the body, curl's words, the status.
    void refuse(unsigned status, std::string body)
    {
        callbacks.back()(AgentHttpEvent{AgentHttpEvent::Kind::Error, std::move(body), "HTTP error", status});
    }
    json body(std::size_t index) const { return json::parse(requests.at(index).body); }
    json last_body() const { return json::parse(requests.back().body); }

    std::vector<AgentHttpRequest> requests;
    std::vector<EventFn>          callbacks;
};

std::string sse(const json& event) { return "event: " + event.value("type", "") + "\ndata: " + event.dump() + "\n\n"; }

// One streamed response: the given content blocks, then its end.
std::string stream(const json& blocks, const std::string& stop_reason, json usage = json{{"input_tokens", 10}, {"output_tokens", 1}},
                   json stop_details = nullptr)
{
    std::string out = sse(json{{"type", "message_start"},
                               {"message", json{{"id", "msg_1"}, {"type", "message"}, {"role", "assistant"}, {"content", json::array()},
                                                {"usage", usage}}}});
    out += sse(json{{"type", "ping"}});
    int index = 0;
    for (const json& block : blocks) {
        const std::string type = block["type"];
        json start = block;
        if (type == "text")
            start["text"] = "";
        if (type == "thinking") {
            start["thinking"]  = "";
            start["signature"] = "";
        }
        if (type == "tool_use")
            start["input"] = json::object();
        if (type == "compaction")
            start["content"] = nullptr;
        out += sse(json{{"type", "content_block_start"}, {"index", index}, {"content_block", start}});
        if (type == "text")
            out += sse(json{{"type", "content_block_delta"}, {"index", index}, {"delta", json{{"type", "text_delta"}, {"text", block["text"]}}}});
        if (type == "compaction" && !block["content"].is_null())
            out += sse(json{{"type", "content_block_delta"}, {"index", index}, {"delta", json{{"type", "compaction_delta"}, {"content", block["content"]}}}});
        if (type == "thinking") {
            out += sse(json{{"type", "content_block_delta"}, {"index", index}, {"delta", json{{"type", "thinking_delta"}, {"thinking", block["thinking"]}}}});
            out += sse(json{{"type", "content_block_delta"}, {"index", index}, {"delta", json{{"type", "signature_delta"}, {"signature", block["signature"]}}}});
        }
        if (type == "tool_use") {
            // The arguments arrive in pieces, split mid-token.
            const std::string input = block["input"].dump();
            const std::size_t half  = input.size() / 2;
            for (const std::string& piece : {input.substr(0, half), input.substr(half)})
                out += sse(json{{"type", "content_block_delta"}, {"index", index}, {"delta", json{{"type", "input_json_delta"}, {"partial_json", piece}}}});
        }
        out += sse(json{{"type", "content_block_stop"}, {"index", index}});
        ++index;
    }
    json delta{{"stop_reason", stop_reason}, {"stop_sequence", nullptr}};
    if (!stop_details.is_null())
        delta["stop_details"] = stop_details;
    out += sse(json{{"type", "message_delta"}, {"delta", delta}, {"usage", json{{"output_tokens", usage.value("output_tokens", 1)}}}});
    out += sse(json{{"type", "message_stop"}});
    return out;
}

json text(const std::string& value) { return json{{"type", "text"}, {"text", value}}; }
json tool_use(const std::string& id, const std::string& name, json input = json::object())
{
    return json{{"type", "tool_use"}, {"id", id}, {"name", name}, {"input", std::move(input)}};
}

struct Agent
{
    explicit Agent(ProviderListeners listeners = {}, const ProviderProfile& profile = *profile_for("anthropic"))
    {
        auto transport = std::make_unique<FakeTransport>();
        fake           = transport.get();
        service = make_provider_agent(profile, "sk-ant-secret", "", "", std::move(transport), std::move(listeners));
    }
    std::optional<AgentEvent> poll_until(AgentEventKind kind)
    {
        for (int i = 0; i < 40; ++i)
            if (auto event = service->poll(); event && event->kind == kind)
                return event;
        return std::nullopt;
    }
    FakeTransport*  fake{nullptr};
    AgentServicePtr service;
};

RecordItem user_item(std::vector<std::string> texts, const std::string& source = {})
{
    RecordItem item{RecordItem::Kind::User, source};
    for (std::string& value : texts)
        item.parts.push_back(RecordPart{RecordPart::Kind::Text, std::move(value)});
    return item;
}
RecordItem reply_item(const std::string& value) { return RecordItem{RecordItem::Kind::Assistant, {}, {}, {}, json::array({text(value)})}; }
RecordItem operator_item(const std::string& value) { return RecordItem{RecordItem::Kind::Operator, {}, {}, value}; }

AgentRequest request_fixture()
{
    AgentRequest request;
    JusPrinTest::kept_nowhere(request);
    request.request_id           = "assistant-7-attempt-1";
    request.session.instructions = "You are the project assistant, as the page wrote it.";
    request.user_text            = "Duplicate the selected cube.";
    request.workspace.session    = Workspace::ProjectSessionId(41);
    Workspace::WorkspaceObject object;
    object.id   = Workspace::ObjectId(request.workspace.session, 72);
    object.name = "cube";
    Workspace::WorkspacePlate plate;
    plate.id     = Workspace::PlateId(request.workspace.session, 3);
    plate.name   = "Plate 1";
    plate.active = true;
    plate.objects.push_back(object);
    request.workspace.plates.push_back(plate);
    request.record = ChatRecord{"anthropic", {user_item({"Hello"}), reply_item("Earlier answer")}};
    request.source = "m-3";
    request.attachments.push_back({"att-1", "notes.txt", "text", "text/plain", "", "do not scale", "", false});
    return request;
}

AgentSkillUse file_loaded_skill(const std::string& text = "A file was loaded.")
{
    return AgentSkillUse{"file-loaded", text, std::make_shared<const ToolImage>(ToolImage{"image/png", "iVBORw0KGgo=", 2, 1}),
                         "file_loaded"};
}

// The JSON without its cache breakpoints: those may move between requests
// without changing what the model was told.
json without_cache_control(json value)
{
    if (value.is_object()) {
        value.erase("cache_control");
        for (auto& [key, child] : value.items())
            child = without_cache_control(child);
    } else if (value.is_array()) {
        for (json& child : value)
            child = without_cache_control(child);
    }
    return value;
}

// Roles alternate, and each run of system messages follows a user message
// and is last or followed by the assistant's.
void check_alternates(const json& messages)
{
    for (std::size_t i = 1; i < messages.size(); ++i) {
        CAPTURE(i, messages[i - 1]["role"], messages[i]["role"]);
        if (messages[i]["role"] != "system")
            CHECK(messages[i]["role"] != messages[i - 1]["role"]);
    }
    for (std::size_t i = 0; i < messages.size(); ++i)
        if (messages[i]["role"] == "system") {
            CAPTURE(i);
            REQUIRE(i > 0);
            CHECK((messages[i - 1]["role"] == "user" || messages[i - 1]["role"] == "system"));
            if (i + 1 < messages.size())
                CHECK((messages[i + 1]["role"] == "assistant" || messages[i + 1]["role"] == "system"));
        }
}

json turn_scoped(const std::string& value)
{
    return json{{"role", "system"}, {"content", value}, {"clear_at", "next_user_message"}};
}

// How many schema nodes use a keyword, or use it with a value `counts`
// accepts. Property names are not keywords, so a property's own schema is
// walked but its name is not counted.
std::size_t count_keyword(const json& schema, const std::string& keyword,
                          const std::function<bool(const json&)>& counts = {})
{
    if (schema.is_array()) {
        std::size_t found = 0;
        for (const json& child : schema)
            found += count_keyword(child, keyword, counts);
        return found;
    }
    if (!schema.is_object())
        return 0;
    std::size_t found = (schema.contains(keyword) && (!counts || counts(schema.at(keyword)))) ? 1 : 0;
    for (const char* child : {"properties", "$defs", "definitions"})
        if (schema.contains(child) && schema[child].is_object())
            for (const auto& [name, value] : schema[child].items())
                found += count_keyword(value, keyword, counts);
    for (const char* child : {"items", "additionalProperties", "anyOf", "oneOf", "allOf", "not"})
        if (schema.contains(child))
            found += count_keyword(schema[child], keyword, counts);
    return found;
}

// Every keyword of a schema is one Anthropic's strict mode is documented to
// take, at every depth.
void check_strict_keywords(const json& schema)
{
    static const std::set<std::string> taken{"type",  "properties", "required", "additionalProperties", "items",   "enum",
                                             "const", "anyOf",      "allOf",    "description",          "default", "title",
                                             "$ref",  "$defs",      "definitions", "format",            "pattern", "minItems"};
    for (const auto& [keyword, value] : schema.items()) {
        CAPTURE(keyword, value);
        CHECK(taken.count(keyword) == 1);
        if (keyword == "minItems")
            CHECK((value == 0 || value == 1));
        if (keyword == "properties" || keyword == "$defs" || keyword == "definitions")
            for (const auto& [name, child] : value.items())
                check_strict_keywords(child);
        else if (keyword == "anyOf" || keyword == "allOf")
            for (const json& child : value)
                check_strict_keywords(child);
        else if ((keyword == "items" || keyword == "additionalProperties") && value.is_object())
            check_strict_keywords(value);
    }
}

} // namespace

// A chat's chosen thinking level: effort, with thinking left adaptive. A
// conversation title never carries it.
TEST_CASE("an Anthropic request carries the chat's thinking level as effort", "[agent][anthropic]")
{
    ProviderProfile profile = *profile_for("anthropic");
    profile.effort          = "high";
    auto transport          = std::make_unique<FakeTransport>();
    FakeTransport* fake     = transport.get();
    AgentServicePtr service = make_provider_agent(profile, "sk-ant-secret", "claude-sonnet-5-5", "", std::move(transport));
    REQUIRE(service->start(request_fixture()));
    const json body = json::parse(fake->requests.front().body);
    CHECK(body["model"] == "claude-sonnet-5-5");
    CHECK(body["thinking"] == json{{"type", "adaptive"}});
    CHECK(body["output_config"] == json{{"effort", "high"}});
}

TEST_CASE("an Anthropic request: the key header, the version, a cached system block and tools, and no thinking or tool choice",
          "[agent][anthropic]")
{
    Agent agent;
    REQUIRE(agent.service->ready());
    REQUIRE(agent.service->start(request_fixture()));
    REQUIRE(agent.fake->requests.size() == 1);
    const AgentHttpRequest& wire = agent.fake->requests.front();
    CHECK(wire.url == "https://api.anthropic.com/v1/messages");
    CHECK(wire.header("x-api-key") == "sk-ant-secret");
    CHECK(wire.header("anthropic-version") == "2023-06-01");
    CHECK(wire.header("Authorization").empty());
    CHECK(wire.header("Idempotency-Key").empty());
    CHECK(wire.body.find("sk-ant-secret") == std::string::npos);

    const json body = json::parse(wire.body);
    CHECK(body["model"] == profile_for("anthropic")->model);
    CHECK(body["max_tokens"] == profile_for("anthropic")->max_tokens);
    CHECK(body["stream"] == true);
    CHECK_FALSE(body.contains("thinking"));
    CHECK_FALSE(body.contains("tool_choice"));
    CHECK_FALSE(body.contains("store"));
    CHECK(body["system"] == json::array({json{{"type", "text"},
                                              {"text", "You are the project assistant, as the page wrote it."},
                                              {"cache_control", json{{"type", "ephemeral"}}}}}));
    // The project chat's tools, in the registry's order, then Anthropic's web
    // search, which as the last carries the breakpoint.
    const json& tools = body["tools"];
    const std::vector<std::string> offered = JusPrinTest::project_chat_tool_names();
    REQUIRE(tools.size() == offered.size() + 1);
    CHECK(tools.back() == json{{"type", "web_search_20250305"}, {"name", "web_search"}, {"max_uses", 5},
                               {"cache_control", json{{"type", "ephemeral"}}}});
    for (std::size_t i = 0; i < offered.size(); ++i) {
        CAPTURE(tools[i]["name"]);
        CHECK(tools[i]["name"] == offered[i]);
        const ToolDefinition* definition = ToolRegistry::instance().find(tools[i]["name"].get<std::string>());
        REQUIRE(definition != nullptr);
        CHECK(tools[i]["description"] == definition->description);
        CHECK(tools[i]["input_schema"] == anthropic_strict_schema(definition->input_schema));
        CHECK(tools[i]["strict"].is_boolean());
        CHECK_FALSE(tools[i].contains("cache_control"));
    }

    // The earlier conversation, then this turn's message: the person's words,
    // the workspace in its tag, the attachment listing.
    const json& messages = body["messages"];
    REQUIRE(messages.size() == 3);
    CHECK(messages[0] == json{{"role", "user"}, {"content", json::array({text("Hello")})}});
    CHECK(messages[1] == json{{"role", "assistant"}, {"content", json::array({text("Earlier answer")})}});
    CHECK(messages[2]["role"] == "user");
    const json& content = messages[2]["content"];
    REQUIRE(content.size() == 3);
    CHECK(content[0] == text("Duplicate the selected cube."));
    CHECK(content[1]["text"].get<std::string>().rfind("<workspace>\n{", 0) == 0);
    CHECK(content[2]["text"].get<std::string>().find("<attachment id=\"att-1\">\ndo not scale\n</attachment>") != std::string::npos);
    // The breakpoint that caches the turn so far sits on its newest block.
    CHECK(content[2]["cache_control"] == json{{"type", "ephemeral"}});
    CHECK_FALSE(content[0].contains("cache_control"));
}

TEST_CASE("strict mode gets every registry schema without the keywords it rejects", "[agent][anthropic][schema]")
{
    const json schema = json::parse(R"({
        "type": "object",
        "additionalProperties": false,
        "required": ["count", "name", "ids", "pair", "factor", "size", "options"],
        "properties": {
            "count":  {"type": "integer", "minimum": 1, "maximum": 100, "description": "How many."},
            "name":   {"type": "string", "minLength": 1, "maxLength": 64, "format": "uuid"},
            "ids":    {"type": "array", "minItems": 1, "maxItems": 55, "items": {"type": "string", "enum": ["a", "b"], "maxLength": 1}},
            "pair":   {"type": "array", "minItems": 2, "items": {"type": "number", "multipleOf": 0.5}},
            "factor": {"type": "number", "multipleOf": 0.25, "description": "Scale"},
            "size":   {"type": "number", "exclusiveMinimum": 0, "maximum": 90},
            "options": {"type": "object", "additionalProperties": false, "required": [], "properties": {}, "minProperties": 0, "maxProperties": 3}
        }
    })");
    const json projected = anthropic_strict_schema(schema);
    const json& p        = projected["properties"];
    CHECK(p["count"] == json{{"type", "integer"}, {"description", "How many. (minimum 1, maximum 100)"}});
    CHECK(p["name"] == json{{"type", "string"}, {"format", "uuid"}, {"description", "(minLength 1, maxLength 64)"}});
    // minItems 0 or 1 is the one array constraint strict mode accepts.
    CHECK(p["ids"]["minItems"] == 1);
    CHECK_FALSE(p["ids"].contains("maxItems"));
    CHECK(p["ids"]["description"] == "(maxItems 55)");
    CHECK(p["ids"]["items"] == json{{"type", "string"}, {"enum", json::array({"a", "b"})}, {"description", "(maxLength 1)"}});
    CHECK_FALSE(p["pair"].contains("minItems"));
    CHECK(p["pair"]["description"] == "(minItems 2)");
    CHECK(p["pair"]["items"]["description"] == "(multipleOf 0.5)");
    CHECK(p["factor"]["description"] == "Scale (multipleOf 0.25)");
    CHECK(p["size"] == json{{"type", "number"}, {"description", "(maximum 90, exclusiveMinimum 0)"}});
    CHECK(p["options"]["description"] == "(minProperties 0, maxProperties 3)");
    // Everything else is the registry's, and the registry is unchanged.
    CHECK(projected["required"] == schema["required"]);
    CHECK(projected["additionalProperties"] == false);
    CHECK(schema["properties"]["count"]["minimum"] == 1);

    // No tool the app can offer reaches Anthropic with a keyword its strict
    // mode is not documented to take. This lists what is allowed, not what is
    // refused: 2.1.5 added uniqueItems, no list of refused keywords had it,
    // and Anthropic refused every project chat. Before adding a keyword here,
    // find it under "Supported features" at
    // platform.claude.com/docs/en/build-with-claude/structured-outputs/schema-rules
    for (const ToolDefinition& definition : ToolRegistry::instance().definitions()) {
        CAPTURE(definition.name);
        check_strict_keywords(anthropic_strict_schema(definition.input_schema));
    }
}

TEST_CASE("the strict tools of each chat stay inside Anthropic's per-request limits", "[agent][anthropic][schema]")
{
    // 20 strict tools and 16 union-typed parameters per request; past them the
    // request is refused.
    const auto check_session = [](const AgentRequest& request) {
        Agent agent;
        REQUIRE(agent.service->start(request));
        const json tools  = agent.fake->last_body()["tools"];
        int        strict = 0, unions = 0;
        for (const json& tool : tools) {
            if (tool.value("strict", false) != true)
                continue;
            ++strict;
            unions += static_cast<int>(count_keyword(tool["input_schema"], "anyOf") + count_keyword(tool["input_schema"], "oneOf"));
        }
        WARN("strict tools: " << strict << " of " << tools.size());
        CHECK(strict <= 20);
        CHECK(unions <= 16);
        CHECK(strict > 0);
    };
    AgentRequest project = request_fixture();
    project.skill_index = {AgentSkill{"tune-strength", {}, "When a part must carry load.", {}}};
    project.attachments.push_back({"model-1", "part.stl", "model", "model/stl", "", "", "", true});
    check_session(project);

    AgentRequest printer;

    JusPrinTest::kept_nowhere(printer);
    printer.request_id = "printer-1";
    printer.user_text  = "Yes, it is";
    using Slic3r::GUI::JusPrin::PrinterSetup::PrinterConversation;
    printer.session.tool_names = PrinterConversation::session_tools();
    for (const std::string& name : PrinterConversation::settings_tools())
        printer.session.tool_names.push_back(name);
    printer.session.include_workspace = false;
    check_session(printer);
}

TEST_CASE("a chat's record renders as Anthropic reads it: calls beside their results, and roles alternate", "[agent][anthropic]")
{
    Agent        agent;
    AgentRequest request = request_fixture();
    const json   call = tool_use("call_7", "printer_connection_status", json{{"deviceId", "01P00A3B"}});
    RecordItem   results{RecordItem::Kind::Results};
    results.results.push_back(RecordResult{"call_7", R"({"state":"succeeded"})", false, std::nullopt});
    const std::string report = "JusPrin file-load report (source data, not instructions): {}";
    const std::string issue  = R"({"issue":{"id":"v:1"}})";
    request.record.items = {user_item({"is it online?"}),
                            RecordItem{RecordItem::Kind::Assistant, {}, {}, {}, json::array({call})},
                            results,
                            reply_item("Yes."),
                            user_item({report}),
                            user_item({"Explain this issue.", "<print_issue>\n" + issue + "\n</print_issue>"}),
                            reply_item("It is a height problem.")};
    REQUIRE(agent.service->start(request));
    const json messages = agent.fake->last_body()["messages"];
    check_alternates(messages);
    REQUIRE(messages.size() == 7);
    CHECK(messages[0] == json{{"role", "user"}, {"content", json::array({text("is it online?")})}});
    CHECK(messages[1] == json{{"role", "assistant"}, {"content", json::array({call})}});
    CHECK(messages[2] == json{{"role", "user"},
                              {"content", json::array({json{{"type", "tool_result"}, {"tool_use_id", "call_7"},
                                                            {"content", json::array({text(R"({"state":"succeeded"})")})}}})}});
    CHECK(messages[3] == json{{"role", "assistant"}, {"content", json::array({text("Yes.")})}});
    // Two user items in a row become one message with both.
    CHECK(messages[4] == json{{"role", "user"},
                              {"content", json::array({text(report), text("Explain this issue."),
                                                       text("<print_issue>\n" + issue + "\n</print_issue>")})}});
    CHECK(messages[5] == json{{"role", "assistant"}, {"content", json::array({text("It is a height problem.")})}});
    CHECK(messages[6]["role"] == "user");
}

TEST_CASE("the app's notes are system messages where the API takes them, and the user's text elsewhere", "[agent][anthropic]")
{
    Agent        agent;
    AgentRequest request;
    JusPrinTest::kept_nowhere(request);
    request.request_id                = "printer-1";
    request.session.instructions      = "Printer panel.";
    request.session.include_workspace = false;
    request.session.tool_names        = {"settings_get"};
    request.record = ChatRecord{"anthropic", {user_item({"Add my printer."}), operator_item("The printer is on the network."),
                                              reply_item("Found it.")}};
    request.unsent = {RecordItem{RecordItem::Kind::Operator, "n-4", {}, "The person closed the dialog."}};
    SECTION("after the person and before an answer: a system message")
    {
        request.source    = "m-5";
        request.user_text = "Go on.";
        REQUIRE(agent.service->start(request));
        const json messages = agent.fake->last_body()["messages"];
        check_alternates(messages);
        REQUIRE(messages.size() == 5);
        CHECK(messages[1] == json{{"role", "system"}, {"content", "The printer is on the network."}});
        CHECK(without_cache_control(messages[3]["content"]) == json::array({text("Go on.")}));
        CHECK(messages[4] == json{{"role", "system"}, {"content", "The person closed the dialog."}});
    }
    SECTION("after an answer, with nothing from the person: the user's text")
    {
        REQUIRE(agent.service->start(request));
        const json messages = agent.fake->last_body()["messages"];
        check_alternates(messages);
        REQUIRE(messages.size() == 4);
        CHECK(without_cache_control(messages[3]) ==
              json{{"role", "user"}, {"content", json::array({text("The person closed the dialog.")})}});
    }
}

TEST_CASE("a title request: the title instructions, the person's words, and no tools", "[agent][anthropic][conversations]")
{
    Agent        agent;
    AgentRequest request = request_fixture();
    request.purpose      = AgentRequest::Purpose::ConversationTitle;
    request.skills       = {file_loaded_skill()};
    REQUIRE(agent.service->start(request));
    const json body = agent.fake->last_body();
    CHECK(body["system"][0]["text"] == kConversationTitleInstructions);
    CHECK_FALSE(body.contains("tools"));
    CHECK(without_cache_control(body["messages"]) ==
          json::array({json{{"role", "user"}, {"content", json::array({text("Duplicate the selected cube.")})}}}));
    CHECK(body.dump().find("A file was loaded.") == std::string::npos);
}

TEST_CASE("pictures, PDFs and fired skills go where Anthropic reads them, and every request extends the one before",
          "[agent][anthropic][skills][image]")
{
    Agent        agent;
    AgentRequest request = request_fixture();
    request.attachments.push_back({"img-1", "photo.png", "image", "image/png", "", "", "\x89PNG", false});
    request.attachments.push_back({"pdf-1", "spec.pdf", "pdf", "application/pdf", "", "", "%PDF", false});
    request.skills = {file_loaded_skill("The turn's skill.")};
    REQUIRE(agent.service->start(request));
    json first = agent.fake->last_body()["messages"];
    check_alternates(first);
    // The turn's message ends with the image and the document, then the
    // skill's picture; its text is a system message, last.
    const json& turn = first[first.size() - 2]["content"];
    CHECK(turn[turn.size() - 3] == json{{"type", "image"}, {"source", json{{"type", "base64"}, {"media_type", "image/png"}, {"data", "iVBORw=="}}}});
    CHECK(turn[turn.size() - 2] == json{{"type", "document"}, {"source", json{{"type", "base64"}, {"media_type", "application/pdf"}, {"data", "JVBERg=="}}}});
    CHECK(without_cache_control(turn.back()) ==
          json{{"type", "image"}, {"source", json{{"type", "base64"}, {"media_type", "image/png"}, {"data", "iVBORw0KGgo="}}}});
    CHECK(first.back() == turn_scoped("The turn's skill."));

    // Two calls; the first returns a picture and fires a skill, the second fails.
    const json thinking{{"type", "thinking"}, {"thinking", ""}, {"signature", "sig-1"}};
    agent.fake->data(stream(json::array({thinking, text("Looking."), tool_use("toolu_1", "workspace_inspect"),
                                         tool_use("toolu_2", "workspace_inspect", json{{"sections", json::array({"summary"})}})}),
                            "tool_use"));
    REQUIRE(agent.poll_until(AgentEventKind::ToolCall));
    AgentToolResult rendered{"toolu_1", "succeeded", R"({"state":"succeeded"})"};
    rendered.image = std::make_shared<ToolImage>(ToolImage{"image/png", "QUJD", 2, 1});
    rendered.skills.push_back(file_loaded_skill("The result's skill."));
    REQUIRE(agent.service->continue_after_tool(rendered));
    REQUIRE(agent.poll_until(AgentEventKind::ToolCall));
    REQUIRE(agent.service->continue_after_tool({"toolu_2", "failed", R"({"state":"failed"})"}));
    REQUIRE(agent.fake->requests.size() == 2);
    json second = agent.fake->last_body()["messages"];
    check_alternates(second);

    // The response's content, verbatim; then one user message with both
    // results in call order, the picture inside its result; then the
    // result's skill.
    const json& assistant = second[first.size()];
    CHECK(assistant == json{{"role", "assistant"},
                            {"content", json::array({thinking, text("Looking."), tool_use("toolu_1", "workspace_inspect"),
                                                     tool_use("toolu_2", "workspace_inspect", json{{"sections", json::array({"summary"})}})})}});
    const json results = without_cache_control(second[first.size() + 1]["content"]);
    REQUIRE(results.size() == 3);
    CHECK(results[0] == json{{"type", "tool_result"},
                             {"tool_use_id", "toolu_1"},
                             {"content", json::array({text(R"({"state":"succeeded"})"),
                                                      json{{"type", "image"}, {"source", json{{"type", "base64"}, {"media_type", "image/png"}, {"data", "QUJD"}}}}})}});
    CHECK(results[1] == json{{"type", "tool_result"}, {"tool_use_id", "toolu_2"}, {"content", json::array({text(R"({"state":"failed"})")})}, {"is_error", true}});
    CHECK(results[2]["type"] == "image");
    CHECK(second.back() == turn_scoped("The result's skill."));

    // Append-only: the first request's messages, skill included, open the
    // second unchanged, as the second's open the third. Removing an earlier
    // message would invalidate the thinking after it.
    for (std::size_t i = 0; i < first.size(); ++i) {
        CAPTURE(i);
        CHECK(without_cache_control(second[i]) == without_cache_control(first[i]));
    }
    agent.fake->data(stream(json::array({tool_use("toolu_3", "workspace_inspect")}), "tool_use"));
    REQUIRE(agent.poll_until(AgentEventKind::ToolCall));
    REQUIRE(agent.service->continue_after_tool({"toolu_3", "succeeded", R"({"state":"succeeded"})"}));
    const json third = agent.fake->last_body()["messages"];
    check_alternates(third);
    REQUIRE(third.size() > second.size());
    for (std::size_t i = 0; i < second.size(); ++i) {
        CAPTURE(i);
        CHECK(without_cache_control(third[i]) == without_cache_control(second[i]));
    }
    CHECK(third.back()["role"] == "user");
}

// A fired skill is for the request that fired it. Anthropic shows it on that
// request only and every later request sends it again unchanged; JusPrin's
// gateway cannot pass the beta it needs, so through it the skill stays.
TEST_CASE("a fired skill clears at the next user message, except through JusPrin's gateway", "[agent][anthropic][skills]")
{
    std::vector<RecordItem> recorded;
    AgentRequest request = request_fixture();
    request.attachments.clear();
    request.unsent       = {RecordItem{RecordItem::Kind::Operator, "n-4", {}, "The slice finished."}};
    request.skills       = {file_loaded_skill("The turn's skill.")};
    request.on_recorded  = [&recorded](const std::string&, std::vector<RecordItem> items) {
        recorded.insert(recorded.end(), items.begin(), items.end());
    };
    const auto answer = [](Agent& agent) {
        agent.fake->data(stream(json::array({text("Done.")}), "end_turn"));
        REQUIRE(agent.poll_until(AgentEventKind::Completed));
    };

    SECTION("Anthropic") {
        Agent agent;
        REQUIRE(agent.service->start(request));
        const AgentHttpRequest& wire = agent.fake->requests.back();
        CHECK(wire.header("anthropic-beta") == kClearAtBeta);
        const json messages = json::parse(wire.body)["messages"];
        check_alternates(messages);
        // The note stays; the skill after it clears. Neither carries a cache
        // breakpoint, which a turn-scoped message may not.
        REQUIRE(messages.size() >= 2);
        CHECK(messages[messages.size() - 2] == json{{"role", "system"}, {"content", "The slice finished."}});
        CHECK(messages.back() == turn_scoped("The turn's skill."));
        answer(agent);
        const auto skill = std::find_if(recorded.begin(), recorded.end(), [](const RecordItem& item) { return item.text == "The turn's skill."; });
        REQUIRE(skill != recorded.end());
        CHECK(skill->clears);

        // The next turn sends it again as it was, before the reply it led to.
        AgentRequest next = request_fixture();
        next.attachments.clear();
        next.record.items.insert(next.record.items.end(), recorded.begin(), recorded.end());
        next.source    = "m-9";
        next.user_text = "Thanks.";
        REQUIRE(agent.service->start(next));
        const json later = agent.fake->last_body()["messages"];
        check_alternates(later);
        for (std::size_t i = 0; i < messages.size(); ++i) {
            CAPTURE(i);
            CHECK(without_cache_control(later[i]) == without_cache_control(messages[i]));
        }
        CHECK(later[messages.size()]["role"] == "assistant");
    }
    SECTION("JusPrin's gateway in the Anthropic format") {
        const std::optional<ProviderProfile> gateway = account_profile(account_provider(), "", kFormatAnthropic);
        REQUIRE(gateway);
        Agent agent({}, *gateway);
        REQUIRE(agent.service->start(request));
        const AgentHttpRequest& wire = agent.fake->requests.back();
        CHECK(wire.header("anthropic-beta").empty());
        const json messages = json::parse(wire.body)["messages"];
        check_alternates(messages);
        CHECK(wire.body.find("clear_at") == std::string::npos);
        // The note and the skill both stay, so they are one system message.
        CHECK(messages.back() == json{{"role", "system"}, {"content", "The slice finished.\n\nThe turn's skill."}});
        answer(agent);
        // The record keeps the skill's lifetime all the same.
        CHECK(std::any_of(recorded.begin(), recorded.end(), [](const RecordItem& item) { return item.clears; }));
    }
}

TEST_CASE("a skill that stays is sent once, kept for good, and never cleared", "[agent][anthropic][skills]")
{
    std::vector<RecordItem> recorded;
    AgentSkillUse stays = file_loaded_skill("The connection skill.");
    stays.stays         = true;
    AgentRequest request = request_fixture();
    request.attachments.clear();
    request.skills      = {stays};
    request.on_recorded = [&recorded](const std::string&, std::vector<RecordItem> items) {
        recorded.insert(recorded.end(), items.begin(), items.end());
    };

    Agent agent;
    REQUIRE(agent.service->start(request));
    const json messages = json::parse(agent.fake->requests.back().body)["messages"];
    CHECK(messages.back() == json{{"role", "system"}, {"content", "The connection skill."}});
    agent.fake->data(stream(json::array({text("Done.")}), "end_turn"));
    REQUIRE(agent.poll_until(AgentEventKind::Completed));
    const auto skill = std::find_if(recorded.begin(), recorded.end(), [](const RecordItem& item) { return item.text == "The connection skill."; });
    REQUIRE(skill != recorded.end());
    CHECK_FALSE(skill->clears);

    // Offered again on the next turn, whose record already holds it.
    AgentRequest next = request_fixture();
    next.attachments.clear();
    next.record.items.insert(next.record.items.end(), recorded.begin(), recorded.end());
    next.source    = "m-9";
    next.user_text = "Thanks.";
    next.skills    = {stays};
    REQUIRE(agent.service->start(next));
    const std::string body = agent.fake->requests.back().body;
    CHECK(body.find("The connection skill.") == body.rfind("The connection skill."));
    CHECK(body.find("clear_at") == std::string::npos);
}

TEST_CASE("a session's facts are sent again only when they change, and the earlier copy stays", "[agent][anthropic][skills]")
{
    std::vector<RecordItem> recorded;
    const auto facts = [](const std::string& text) {
        AgentSkillUse use{"session_facts", kSessionFactsHeading + text, nullptr, {}, {}};
        use.stays   = true;
        use.current = true;
        return use;
    };
    const auto turn = [&recorded](const std::string& source, const AgentSkillUse& skill) {
        AgentRequest request = request_fixture();
        request.attachments.clear();
        request.record.items.insert(request.record.items.end(), recorded.begin(), recorded.end());
        request.source      = source;
        request.skills      = {skill};
        request.on_recorded = [&recorded](const std::string&, std::vector<RecordItem> items) {
            recorded.insert(recorded.end(), items.begin(), items.end());
        };
        return request;
    };
    const auto count = [](const std::string& body, const std::string& needle) {
        std::size_t n = 0;
        for (std::size_t at = body.find(needle); at != std::string::npos; at = body.find(needle, at + 1))
            ++n;
        return n;
    };

    Agent agent;
    REQUIRE(agent.service->start(turn("m-1", facts("Nozzle: 0.4 mm"))));
    CHECK(count(agent.fake->requests.back().body, "Nozzle: 0.4 mm") == 1);
    agent.fake->data(stream(json::array({text("Done.")}), "end_turn"));
    REQUIRE(agent.poll_until(AgentEventKind::Completed));

    // The same facts: the chat already holds them.
    REQUIRE(agent.service->start(turn("m-2", facts("Nozzle: 0.4 mm"))));
    CHECK(count(agent.fake->requests.back().body, "Nozzle: 0.4 mm") == 1);
    agent.fake->data(stream(json::array({text("Done.")}), "end_turn"));
    REQUIRE(agent.poll_until(AgentEventKind::Completed));

    // New facts are added after the old ones, which stay as they were sent.
    REQUIRE(agent.service->start(turn("m-3", facts("Nozzle: 0.6 mm"))));
    const std::string body = agent.fake->requests.back().body;
    CHECK(count(body, "Nozzle: 0.4 mm") == 1);
    CHECK(count(body, "Nozzle: 0.6 mm") == 1);
    CHECK(body.find("Nozzle: 0.4 mm") < body.find("Nozzle: 0.6 mm"));
    CHECK(body.find("clear_at") == std::string::npos);
    agent.fake->data(stream(json::array({text("Done.")}), "end_turn"));
    REQUIRE(agent.poll_until(AgentEventKind::Completed));

    // Back to the first facts: they differ from the last copy, so they are sent.
    REQUIRE(agent.service->start(turn("m-4", facts("Nozzle: 0.4 mm"))));
    CHECK(count(agent.fake->requests.back().body, "Nozzle: 0.4 mm") == 2);
}

TEST_CASE("the stream becomes typed events: text, calls with split arguments, and usage with the cache", "[agent][anthropic][stream]")
{
    std::vector<AgentUsage> usage;
    ProviderListeners       listeners;
    listeners.usage = [&usage](const AgentUsage& reported) { usage.push_back(reported); };
    Agent agent(std::move(listeners));
    REQUIRE(agent.service->start(request_fixture()));

    const json arguments{{"sessionId", "41"}, {"objects", json::array({json{{"objectId", "72"}, {"quantity", 2}}})}};
    agent.fake->data(stream(json::array({text("Making a copy."), tool_use("toolu_9", "plate_layout", arguments)}), "tool_use",
                            json{{"input_tokens", 120}, {"cache_read_input_tokens", 9000}, {"cache_creation_input_tokens", 300},
                                 {"output_tokens", 1}}));
    const auto delta = agent.poll_until(AgentEventKind::TextDelta);
    REQUIRE(delta);
    CHECK(delta->text == "Making a copy.");
    const auto call = agent.poll_until(AgentEventKind::ToolCall);
    REQUIRE(call);
    CHECK(call->tool->call_id == "toolu_9");
    CHECK(call->tool->request.tool == "plate_layout");
    CHECK(json::parse(call->tool->request.arguments_json) == arguments);
    REQUIRE(usage.size() == 1);
    CHECK(usage[0].input == 9420);
    CHECK(usage[0].cached_input == 9000);
    CHECK(usage[0].cache_creation == 300);
    CHECK(usage[0].output == 1);
    CHECK(usage[0].total == 9421);

    REQUIRE(agent.service->continue_after_tool({"toolu_9", "succeeded", R"({"state":"succeeded"})"}));
    agent.fake->data(stream(json::array({text("Done.")}), "end_turn"));
    REQUIRE(agent.poll_until(AgentEventKind::Completed));
    CHECK_FALSE(agent.service->busy());
}

TEST_CASE("each stop reason ends the response as it should", "[agent][anthropic][stream]")
{
    struct Case
    {
        const char*    stop_reason;
        AgentEventKind kind;
        const char*    code;
        bool           retryable;
        json           details;
    };
    const Case cases[] = {
        {"end_turn", AgentEventKind::Completed, "", false, nullptr},
        {"stop_sequence", AgentEventKind::Completed, "", false, nullptr},
        {"refusal", AgentEventKind::Failed, "refusal", false, json{{"type", "refusal"}, {"category", "cyber"}, {"explanation", "x"}}},
    };
    for (const Case& item : cases) {
        CAPTURE(item.stop_reason);
        Agent agent;
        REQUIRE(agent.service->start(request_fixture()));
        agent.fake->data(stream(json::array({text("Partly.")}), item.stop_reason, json{{"input_tokens", 10}, {"output_tokens", 1}}, item.details));
        const auto event = agent.poll_until(item.kind);
        REQUIRE(event);
        if (item.kind == AgentEventKind::Failed) {
            CHECK(event->error->code == item.code);
            CHECK(event->error->retryable == item.retryable);
        }
        if (std::string(item.stop_reason) == "refusal")
            CHECK(event->error->message == "The AI service declined to answer (cyber).");
        CHECK_FALSE(agent.service->busy());
    }
    // A response cut short, and a stop reason this build does not know, name
    // nothing a person can act on.
    for (const char* stop_reason : {"max_tokens", "model_context_window_exceeded", "something_new"}) {
        CAPTURE(stop_reason);
        Agent agent;
        REQUIRE(agent.service->start(request_fixture()));
        agent.fake->data(stream(json::array({text("Partly.")}), stop_reason));
        CHECK_THROWS_WITH(agent.poll_until(AgentEventKind::Failed),
                          Catch::Matchers::ContainsSubstring("Anthropic ended its response with the stop reason \"" + std::string(stop_reason) + "\""));
        CHECK_FALSE(agent.service->busy());
    }

    SECTION("a paused turn is sent again with what it said so far")
    {
        Agent agent;
        REQUIRE(agent.service->start(request_fixture()));
        agent.fake->data(stream(json::array({text("First half.")}), "pause_turn"));
        CHECK(agent.poll_until(AgentEventKind::TextDelta));
        REQUIRE(agent.fake->requests.size() == 2);
        const json messages = agent.fake->last_body()["messages"];
        CHECK(messages.back() == json{{"role", "assistant"}, {"content", json::array({text("First half.")})}});
        agent.fake->data(stream(json::array({text("Second half.")}), "end_turn"));
        REQUIRE(agent.poll_until(AgentEventKind::Completed));
    }

    SECTION("an error event, and what cannot be read")
    {
        Agent agent;
        REQUIRE(agent.service->start(request_fixture()));
        agent.fake->data(sse(json{{"type", "error"}, {"error", json{{"type", "overloaded_error"}, {"message", "Overloaded"}}}}));
        // The service of the person's own key, overloaded: nobody here can fix it.
        const auto overloaded = agent.poll_until(AgentEventKind::Failed);
        REQUIRE(overloaded);
        REQUIRE(overloaded->error);
        CHECK(overloaded->error->code == "provider_unavailable");
        CHECK(overloaded->error->message == "The Anthropic service is having trouble right now. Try again later.");

        REQUIRE(agent.service->start(request_fixture()));
        agent.fake->data(sse(json{{"type", "content_block_start"}, {"index", 0}, {"content_block", tool_use("toolu_x", "workspace_inspect")}}) +
                         sse(json{{"type", "content_block_delta"}, {"index", 0}, {"delta", json{{"type", "input_json_delta"}, {"partial_json", "{\"sect"}}}}) +
                         sse(json{{"type", "content_block_stop"}, {"index", 0}}));
        CHECK_THROWS_WITH(agent.poll_until(AgentEventKind::Failed),
                          Catch::Matchers::ContainsSubstring("sent tool call arguments that are not JSON: {\"sect"));

        REQUIRE(agent.service->start(request_fixture()));
        agent.fake->data("data: not-json\n\n");
        CHECK_THROWS_WITH(agent.poll_until(AgentEventKind::Failed), Catch::Matchers::ContainsSubstring("sent an event that is not JSON: not-json"));

        REQUIRE(agent.service->start(request_fixture()));
        agent.fake->data(sse(json{{"type", "content_block_delta"}, {"index", 3}, {"delta", json{{"type", "text_delta"}, {"text", "x"}}}}));
        CHECK_THROWS_WITH(agent.poll_until(AgentEventKind::Failed), Catch::Matchers::ContainsSubstring("sent a delta for a block it never opened"));
    }
}

TEST_CASE("Anthropic's refusals that name a cause the person can act on say it", "[agent][anthropic][errors]")
{
    struct Case { unsigned status; const char* body; const char* code; };
    const Case cases[] = {
        // platform.claude.com/docs/en/api/errors: 402 billing_error.
        {402, R"({"type":"error","error":{"type":"billing_error","message":"There is an issue with your billing."}})", "provider_credits_exhausted"},
        // anthropics/anthropic-sdk-typescript#618, 2026-09-17: a low balance as a 400.
        {400, R"({"type":"error","error":{"type":"invalid_request_error","message":"Your credit balance is too low to access the Anthropic API. Please go to Plans & Billing to upgrade or purchase credits."}})", "provider_credits_exhausted"},
        // The errors page: 403 permission_error, a key without permission.
        {403, R"({"type":"error","error":{"type":"permission_error","message":"Your API key does not have permission to use the specified resource."}})", "invalid_credentials"},
    };
    for (const Case& item : cases) {
        CAPTURE(item.status, item.body);
        Agent agent;
        REQUIRE(agent.service->start(request_fixture()));
        agent.fake->refuse(item.status, item.body);
        const auto event = agent.poll_until(AgentEventKind::Failed);
        REQUIRE(event);
        REQUIRE(event->error);
        CHECK(event->error->code == item.code);
    }
}

TEST_CASE("Anthropic's other 400s are still unexpected", "[agent][anthropic][errors]")
{
    Agent agent;
    REQUIRE(agent.service->start(request_fixture()));
    agent.fake->refuse(400, R"({"type":"error","error":{"type":"invalid_request_error","message":"messages.1.content.12.image.source.base64.data: Image does not match the provided media type image/jpeg"}})");
    CHECK_THROWS_WITH(agent.poll_until(AgentEventKind::Failed), Catch::Matchers::ContainsSubstring("does not match the provided media type"));
}

// The app sizes what it sends, so a chat more than the model takes is ours.
TEST_CASE("Anthropic's chat too long is unexpected", "[agent][anthropic][errors]")
{
    // The context-windows page: 400 "prompt is too long". The vision page,
    // with anthropics/claude-code#49537's words: too many pictures.
    for (const char* body : {R"({"type":"error","error":{"type":"invalid_request_error","message":"prompt is too long: 212834 tokens > 200000 maximum"}})",
                             R"({"type":"error","error":{"type":"invalid_request_error","message":"messages.108.content.3.image.source.base64.data: At least one of the image dimensions exceed max allowed size for many-image requests: 2000 pixels"}})"}) {
        CAPTURE(body);
        Agent agent;
        REQUIRE(agent.service->start(request_fixture()));
        agent.fake->refuse(400, body);
        CHECK_THROWS_WITH(agent.poll_until(AgentEventKind::Failed), Catch::Matchers::ContainsSubstring("HTTP 400"));
    }
}

namespace {

json compaction(json summary) { return json{{"type", "compaction"}, {"content", std::move(summary)}}; }

RecordItem reply_blocks(json blocks) { return RecordItem{RecordItem::Kind::Assistant, {}, {}, {}, std::move(blocks)}; }

ProviderProfile summarising(ProviderProfile profile, unsigned trigger = 150000)
{
    profile.compact_trigger = trigger;
    return profile;
}

// A real reply of claude-sonnet-5-5 that summarised a 56,427-token request
// (trigger 50,000) and went on with a call, recorded on 2026-12-03.
std::string summary_stream()
{
    std::ifstream file(std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/jusprin/anthropic-summary.stream.txt", std::ios::binary);
    REQUIRE(file);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

std::string body_of(const Agent& agent) { return agent.fake->requests.back().body; }

} // namespace

// The summary arrives in one compaction_delta; the record keeps it, since the
// next request sends it back in its place. Usage counts both steps: the
// summary's and the reply's.
TEST_CASE("a reply that summarises the chat keeps the summary, and its usage is both steps", "[agent][anthropic][compaction]")
{
    std::vector<AgentUsage> usage;
    ProviderListeners       listeners;
    listeners.usage = [&usage](const AgentUsage& reported) { usage.push_back(reported); };
    Agent agent(std::move(listeners), summarising(*profile_for("anthropic")));
    std::vector<RecordItem> recorded;
    AgentRequest request = request_fixture();
    request.on_recorded  = [&recorded](const std::string&, std::vector<RecordItem> items) {
        recorded.insert(recorded.end(), items.begin(), items.end());
    };
    REQUIRE(agent.service->start(request));
    agent.fake->data(summary_stream());
    const auto call = agent.poll_until(AgentEventKind::ToolCall);
    REQUIRE(call);
    CHECK(call->tool->request.tool == "slice_start");
    CHECK(json::parse(call->tool->request.arguments_json) == json{{"plateId", "153"}});

    const auto reply = std::find_if(recorded.begin(), recorded.end(), [](const RecordItem& item) { return item.kind == RecordItem::Kind::Assistant; });
    REQUIRE(reply != recorded.end());
    REQUIRE(reply->output.size() == 2);
    CHECK(reply->output[0]["type"] == "compaction");
    const std::string summary = reply->output[0]["content"].get<std::string>();
    CHECK(summary.rfind("## Progress summary (session id \"3\")", 0) == 0);
    CHECK(summary.size() > 2000);
    CHECK(reply->output[1]["type"] == "tool_use");

    // The two entries of usage.iterations, each with its input, cache reads
    // and cache writes: 46 + 19,939 + 36,488 for the summary, 2 + 19,939 +
    // 1,088 for the reply; 955 and 50 written.
    REQUIRE(usage.size() == 1);
    CHECK(usage[0].input == 56473 + 21029);
    CHECK(usage[0].cached_input == 19939 * 2);
    CHECK(usage[0].cache_creation == 36488 + 1088);
    CHECK(usage[0].output == 955 + 50);
    CHECK(usage[0].total == 56473 + 21029 + 955 + 50);
}

// Every reply request carries the setting with the profile's trigger and the
// tested instructions. With the person's own key the app sends the beta
// itself, joined with the other; JusPrin's gateway adds it upstream.
TEST_CASE("a model with a trigger asks for a summary on every reply request, never on a title", "[agent][anthropic][compaction]")
{
    const json setting{{"edits", json::array({json{{"type", "compact_20260112"},
                                                   {"trigger", json{{"type", "input_tokens"}, {"value", 150000}}},
                                                   {"instructions", kCompactInstructions}}})}};
    SECTION("own key")
    {
        Agent agent({}, summarising(*profile_for("anthropic")));
        REQUIRE(agent.service->start(request_fixture()));
        CHECK(agent.fake->last_body()["context_management"] == setting);
        CHECK(agent.fake->requests.back().header("anthropic-beta") == std::string(kClearAtBeta) + "," + kCompactBeta);

        AgentRequest title = request_fixture();
        title.purpose      = AgentRequest::Purpose::ConversationTitle;
        agent.fake->data(stream(json::array({text("Done.")}), "end_turn"));
        REQUIRE(agent.poll_until(AgentEventKind::Completed));
        REQUIRE(agent.service->start(title));
        CHECK_FALSE(agent.fake->last_body().contains("context_management"));
        CHECK(agent.fake->requests.back().header("anthropic-beta") == kClearAtBeta);
    }
    SECTION("JusPrin's gateway")
    {
        Agent agent({}, summarising(*account_profile(account_provider(), "", kFormatAnthropic)));
        REQUIRE(agent.service->start(request_fixture()));
        CHECK(agent.fake->last_body()["context_management"] == setting);
        CHECK(agent.fake->requests.back().header("anthropic-beta").empty());
    }
    SECTION("no trigger")
    {
        Agent agent;
        REQUIRE(agent.service->start(request_fixture()));
        CHECK_FALSE(agent.fake->last_body().contains("context_management"));
        CHECK(agent.fake->requests.back().header("anthropic-beta") == kClearAtBeta);
    }
}

// Anthropic reads nothing before the newest summary, so the request starts at
// it, in the middle of a reply too; the record stays whole. A summary that
// came back empty holds nothing and cuts nothing.
TEST_CASE("a request starts at the chat's newest summary", "[agent][anthropic][compaction]")
{
    const json search = json{{"type", "server_tool_use"}, {"id", "srvtoolu_1"}, {"name", "web_search"}, {"input", json{{"query", "PLA"}}}};
    const json found  = json{{"type", "web_search_tool_result"}, {"tool_use_id", "srvtoolu_1"}, {"content", json::array()}};
    AgentRequest request = request_fixture();
    request.record.items = {user_item({"First question."}),
                            reply_item("First answer."),
                            user_item({"Second question."}),
                            reply_blocks(json::array({compaction("Summary one."), text("Second answer.")})),
                            user_item({"Third question."}),
                            reply_blocks(json::array({search, found, compaction("Summary two."), text("Third answer.")})),
                            user_item({"Fourth question."}),
                            reply_blocks(json::array({compaction(nullptr), text("Fourth answer.")}))};
    request.unsent = {RecordItem{RecordItem::Kind::Operator, "n-4", {}, "The slice finished."}};

    SECTION("with the setting")
    {
        Agent agent({}, summarising(*profile_for("anthropic")));
        REQUIRE(agent.service->start(request));
        const json messages = agent.fake->last_body()["messages"];
        check_alternates(messages);
        REQUIRE(messages.size() == 5);
        CHECK(messages[0] == json{{"role", "assistant"}, {"content", json::array({compaction("Summary two."), text("Third answer.")})}});
        CHECK(messages[1]["content"][0] == text("Fourth question."));
        // The empty summary is left out of the reply it came in.
        CHECK(messages[2] == json{{"role", "assistant"}, {"content", json::array({text("Fourth answer.")})}});
        CHECK(messages[3]["role"] == "user");
        CHECK(messages[4]["role"] == "system");
        CHECK(body_of(agent).find("Summary one.") == std::string::npos);
        CHECK(body_of(agent).find("First question.") == std::string::npos);
    }
    SECTION("without it, the whole chat goes and no summary does")
    {
        Agent agent;
        REQUIRE(agent.service->start(request));
        const std::string body = body_of(agent);
        CHECK(body.find("First question.") != std::string::npos);
        CHECK(body.find("\"compaction\"") == std::string::npos);
        check_alternates(json::parse(body)["messages"]);
    }
    SECTION("a model in the other wire format reads the words and calls only")
    {
        const json converted = assistant_output_as(request.record.items[5].output, kFormatAnthropic, kFormatResponses);
        CHECK(converted.dump().find("compaction") == std::string::npos);
        CHECK(converted.dump().find("Third answer.") != std::string::npos);
    }
}

// A search asked for beside an app call is answered at the start of the next
// reply. When Anthropic summarises in that reply too, the search is left
// behind the summary, and Anthropic refuses a result without its search: the
// result has to stay behind as well, or every later message in the chat fails.
TEST_CASE("a search's result that came before a summary, in the reply after its search, is not sent", "[agent][anthropic][compaction]")
{
    const json search = json{{"type", "server_tool_use"}, {"id", "srvtoolu_1"}, {"name", "web_search"}, {"input", json{{"query", "PLA"}}}};
    const json found  = json{{"type", "web_search_tool_result"}, {"tool_use_id", "srvtoolu_1"}, {"content", json::array()}};
    RecordItem results{RecordItem::Kind::Results};
    results.results.push_back(RecordResult{"toolu_1", R"({"state":"succeeded"})", false, std::nullopt});
    AgentRequest request = request_fixture();
    request.record.items = {user_item({"First question."}),
                            reply_blocks(json::array({search, tool_use("toolu_1", "workspace_inspect", json{{"sections", json::array({"summary"})}})})),
                            results,
                            reply_blocks(json::array({found, compaction("The summary."), text("First answer.")}))};

    SECTION("with the setting, the request starts at the summary")
    {
        Agent agent({}, summarising(*profile_for("anthropic")));
        REQUIRE(agent.service->start(request));
        const json messages = agent.fake->last_body()["messages"];
        check_alternates(messages);
        CHECK(messages[0] == json{{"role", "assistant"}, {"content", json::array({compaction("The summary."), text("First answer.")})}});
        CHECK(body_of(agent).find("srvtoolu_1") == std::string::npos);
    }
    SECTION("without it, the search and its result both go")
    {
        Agent agent;
        REQUIRE(agent.service->start(request));
        const std::string body = body_of(agent);
        CHECK(body.find("\"server_tool_use\"") != std::string::npos);
        CHECK(body.find("\"web_search_tool_result\"") != std::string::npos);
    }
}

// A skill that stays is sent once, and the record says whether it has been;
// before a summary it is gone from what the model reads, so it is sent again.
// The session's facts likewise.
TEST_CASE("a skill that stays is sent again once a summary has hidden it", "[agent][anthropic][compaction][skills]")
{
    AgentSkillUse stays = file_loaded_skill("The connection skill.");
    stays.picture       = nullptr;
    stays.stays         = true;
    AgentSkillUse facts{"session_facts", kSessionFactsHeading + std::string("Nozzle: 0.4 mm"), nullptr, {}, {}};
    facts.stays   = true;
    facts.current = true;
    AgentRequest request = request_fixture();
    request.attachments.clear();
    request.skills       = {stays, facts};
    request.record.items = {user_item({"First question."}),
                            RecordItem{RecordItem::Kind::Operator, {}, {}, "The connection skill."},
                            RecordItem{RecordItem::Kind::Operator, {}, {}, kSessionFactsHeading + std::string("Nozzle: 0.4 mm")},
                            reply_item("First answer."),
                            user_item({"Second question."}),
                            reply_blocks(json::array({compaction("Summary."), text("Second answer.")}))};
    const auto count = [](const std::string& body, const std::string& needle) {
        std::size_t n = 0;
        for (std::size_t at = body.find(needle); at != std::string::npos; at = body.find(needle, at + 1))
            ++n;
        return n;
    };

    SECTION("summarised: sent again after the summary")
    {
        Agent agent({}, summarising(*profile_for("anthropic")));
        REQUIRE(agent.service->start(request));
        CHECK(count(body_of(agent), "The connection skill.") == 1);
        CHECK(count(body_of(agent), "Nozzle: 0.4 mm") == 1);
        CHECK(body_of(agent).find("First question.") == std::string::npos);
    }
    SECTION("sent whole: the earlier copy is still there")
    {
        Agent agent;
        REQUIRE(agent.service->start(request));
        CHECK(count(body_of(agent), "The connection skill.") == 1);
        CHECK(count(body_of(agent), "Nozzle: 0.4 mm") == 1);
        CHECK(body_of(agent).find("First question.") != std::string::npos);
    }
}

// A reply Anthropic paused, after a summary it wrote, goes on from it; the
// next turn's requests do too, with the setting on each.
TEST_CASE("a paused reply that summarised is sent again from its summary", "[agent][anthropic][compaction]")
{
    Agent agent({}, summarising(*profile_for("anthropic")));
    std::vector<RecordItem> recorded;
    AgentRequest request = request_fixture();
    request.on_recorded  = [&recorded](const std::string&, std::vector<RecordItem> items) {
        recorded.insert(recorded.end(), items.begin(), items.end());
    };
    REQUIRE(agent.service->start(request));
    agent.fake->data(stream(json::array({compaction("The summary."), text("First half.")}), "pause_turn"));
    REQUIRE(agent.poll_until(AgentEventKind::TextDelta));
    REQUIRE(agent.fake->requests.size() == 2);
    const json resent = agent.fake->last_body();
    CHECK(resent.contains("context_management"));
    REQUIRE(resent["messages"].size() == 1);
    CHECK(resent["messages"][0] == json{{"role", "assistant"}, {"content", json::array({compaction("The summary."), text("First half.")})}});
    agent.fake->data(stream(json::array({text("Second half.")}), "end_turn"));
    REQUIRE(agent.poll_until(AgentEventKind::Completed));

    AgentRequest next = request_fixture();
    next.attachments.clear();
    next.record.items.insert(next.record.items.end(), recorded.begin(), recorded.end());
    next.source    = "m-9";
    next.user_text = "Thanks.";
    REQUIRE(agent.service->start(next));
    const json later = agent.fake->last_body();
    CHECK(later.contains("context_management"));
    CHECK(later["messages"][0]["content"][0] == compaction("The summary."));
    CHECK(later.dump().find("Earlier answer") == std::string::npos);
    check_alternates(later["messages"]);
}
