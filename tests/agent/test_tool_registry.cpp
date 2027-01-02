#include <catch2/catch_all.hpp>

#include "slic3r/GUI/JusPrin/Agent/ToolRegistry.hpp"
#include "slic3r/GUI/JusPrin/Agent/ToolResults.hpp"
#include "../jusprin_support/FakeWorkspace.hpp"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Slic3r::GUI::JusPrin::Agent;
using nlohmann::json;

namespace {

bool structurally_valid_schema(const json& schema)
{
    if (!schema.is_object() || schema.value("type", "") != "object" || !schema.contains("properties") ||
        !schema["properties"].is_object() || !schema.contains("required") || !schema["required"].is_array() ||
        schema.value("additionalProperties", true))
        return false;
    for (const json& required : schema["required"])
        if (!required.is_string() || !schema["properties"].contains(required.get<std::string>()))
            return false;
    for (const auto& property : schema["properties"].items())
        if (!property.value().is_object() || !property.value().contains("type") ||
            !(property.value()["type"].is_string() || property.value()["type"].is_array()))
            return false;
    return true;
}

// Each word list in a result schema that does not say which of its words need
// a sentence, and each word that names a sentence field its object lacks.
void word_list_problems(const json& schema, const std::string& path, std::vector<std::string>& problems)
{
    if (!schema.is_object())
        return;
    if (schema.contains("enum") && !schema.contains("explainedBy"))
        problems.push_back(path + " lists words without saying which need a sentence");
    if (const auto properties = schema.find("properties"); properties != schema.end())
        for (const auto& property : properties->items()) {
            const std::string child = path + "." + property.key();
            if (const auto explained = property.value().find("explainedBy"); explained != property.value().end())
                for (const auto& word : explained->items()) {
                    const std::string field = word.value().get<std::string>();
                    if (!properties->contains(field) || (*properties)[field].value("type", json()) != "string")
                        problems.push_back(child + " explains " + word.key() + " in " + field + ", which is not a text field beside it");
                }
            word_list_problems(property.value(), child, problems);
        }
    if (const auto items = schema.find("items"); items != schema.end()) {
        // A word in a list has no field beside it to hold its sentence.
        if (items->is_object() && !items->value("explainedBy", json::object()).empty())
            problems.push_back(path + "[] explains a word, and a list entry has no field beside it");
        word_list_problems(*items, path + "[]", problems);
    }
    if (const auto more = schema.find("additionalProperties"); more != schema.end() && more->is_object())
        word_list_problems(*more, path + ".*", problems);
}

std::vector<std::string> names(const std::vector<std::reference_wrapper<const ToolDefinition>>& definitions)
{
    std::vector<std::string> result;
    for (const ToolDefinition& definition : definitions)
        result.push_back(definition.name);
    return result;
}

} // namespace

TEST_CASE("tool registry definitions are unique deterministic and schema-backed", "[tools][registry]")
{
    const auto& definitions = ToolRegistry::instance().definitions();
    REQUIRE_FALSE(definitions.empty());

    std::vector<std::string> ordered;
    std::set<std::string> unique;
    for (const ToolDefinition& definition : definitions) {
        ordered.push_back(definition.name);
        unique.insert(definition.name);
        CHECK_FALSE(definition.title.empty());
        CHECK_FALSE(definition.description.empty());
        CHECK(structurally_valid_schema(definition.input_schema));
        CHECK(structurally_valid_schema(definition.output_schema));
        CHECK(ToolRegistry::instance().find(definition.name) == &definition);
    }

    CHECK(std::is_sorted(ordered.begin(), ordered.end()));
    CHECK(unique.size() == definitions.size());
    CHECK(ToolRegistry::instance().find("not_a_tool") == nullptr);
}

TEST_CASE("tool registry applies declared adapter exposure", "[tools][registry][exposure]")
{
    CHECK(names(ToolRegistry::instance().exposed(ToolExposure::InApp)) ==
          std::vector<std::string>{"activity_cancel", "calibration_generate", "export_file", "issue_report_open", "object_add_shape", "object_analyze", "object_divide", "object_divide_preview", "object_import", "object_mark_region", "object_merge", "object_place", "object_repair", "plate_layout", "presets_list", "print_dialog_open", "printer_list", "printer_setup", "printer_setup_preview", "project_attachment_read", "project_delete_items", "project_open", "settings_apply_patch", "settings_get", "settings_preview_patch", "settings_search", "setup_record", "skill_read", "slice_inspect", "slice_report", "slice_start", "view_render", "workspace_inspect"});
    CHECK(names(ToolRegistry::instance().exposed(ToolExposure::Mcp)) ==
          std::vector<std::string>{"activity_cancel", "calibration_generate", "export_file", "object_add_shape", "object_analyze", "object_divide", "object_divide_preview", "object_import_file", "object_mark_region", "object_merge", "object_place", "object_repair", "plate_layout", "presets_list", "print_dialog_open", "printer_list", "printer_setup", "printer_setup_preview", "project_attachment_read", "project_delete_items", "project_open", "settings_apply_patch", "settings_get", "settings_preview_patch", "settings_search", "slice_inspect", "slice_report", "slice_start", "view_render", "workspace_inspect"});

    REQUIRE(ToolRegistry::instance().find("object_import") != nullptr);
    CHECK(ToolRegistry::instance().find("object_import")->availability == ToolAvailability::Always);
}

TEST_CASE("tool registry is the argument validation boundary", "[tools][registry][validation]")
{
    const ToolDefinition& layout = *ToolRegistry::instance().find("plate_layout");
    const auto copies = [](json object_id) {
        return json::array({json{{"objectId", std::move(object_id)}, {"quantity", 2}}});
    };
    CHECK(ToolRegistry::instance().validate_call(layout, json{{"sessionId", "41"}, {"objects", copies("72")}}.dump()).valid());
    CHECK_FALSE(ToolRegistry::instance().validate_call(layout, json{{"sessionId", "41"}, {"objects", copies(72)}}.dump()).valid());
    CHECK_FALSE(ToolRegistry::instance()
                    .validate_call(layout, json{{"sessionId", "41"}, {"objects", copies("72")}, {"actionClass", "read_only"}}.dump())
                    .valid());

    const ToolDefinition& inspect = *ToolRegistry::instance().find("workspace_inspect");
    CHECK(ToolRegistry::instance().validate_call(inspect, "{}").valid());
    CHECK_FALSE(ToolRegistry::instance().validate_call(inspect, json{{"extra", true}}.dump()).valid());
}

TEST_CASE("Settings schemas validate canonical results and argument decoding is shape-only", "[tools][settings]")
{
    using namespace Slic3r::GUI::JusPrin::Workspace;
    const auto& registry = ToolRegistry::instance();
    FakeWorkspace workspace;
    auto snapshot = workspace.snapshot();
    CHECK(registry.validate_output(*registry.find("settings_search"),
                                   settings_search_result(workspace.search_settings({""}), SettingsScope::Process, snapshot)));
    CHECK(registry.validate_output(*registry.find("settings_get"),
                                   settings_read_result(workspace.read_settings({"layer_height", "bad"}), SettingsScope::Process, snapshot)));
    for (auto value : {"0.25", "invalid"}) {
        auto preview = workspace.preview_settings({{{"layer_height", value}}});
        CHECK(registry.validate_output(*registry.find("settings_preview_patch"), settings_preview_result(preview, SettingsScope::Process, snapshot)));
        CHECK(registry.validate_output(*registry.find("settings_apply_patch"), settings_apply_result(preview, SettingsScope::Process, snapshot, false)));
    }
    // A question of OrcaSlicer's is forwarded whole, with what its Yes sets,
    // and leaves the patch valid.
    auto asked = workspace.preview_settings({{{"layer_height", "0.25"}}});
    const std::string question(600, 'q');
    asked.warnings.push_back({"layer_height", "skipped_confirmation", question, {}, {"enable_prime_tower=1"}});
    const auto asked_result = settings_preview_result(asked, SettingsScope::Process, snapshot);
    CHECK(registry.validate_output(*registry.find("settings_preview_patch"), asked_result));
    CHECK(asked_result["valid"] == true);
    CHECK(asked_result["warnings"].back()["code"] == "skipped_confirmation");
    CHECK(asked_result["warnings"].back()["message"] == question);
    CHECK(asked_result["warnings"].back()["suggestions"] == json::array({"enable_prime_tower=1"}));
    CHECK(asked_result["truncated"] == false);
    const SettingsTarget printer{SettingsScope::Printer, {}, "Fixture printer"};
    const auto printer_read = settings_read_result(workspace.read_settings({"machine_start_gcode"}, printer), SettingsScope::Printer, snapshot);
    CHECK(registry.validate_output(*registry.find("settings_get"), printer_read));
    CHECK(printer_read["scope"] == "printer");
    CHECK(printer_read["presetName"] == "Fixture printer");

    const auto& preview_tool = *registry.find("settings_preview_patch");
    const auto decoded = registry.validate_call(preview_tool, R"({"scope":"process","changes":{"unknown":true,"wall_loops":4,"layer_height":0.25}})");
    REQUIRE(decoded.valid());
    CHECK(json::parse(decoded.arguments_json)["changes"] == json{{"unknown", "1"}, {"wall_loops", "4"}, {"layer_height", "0.25"}});
    CHECK_FALSE(registry.validate_call(preview_tool, R"({"scope":"process","changes":{}})").valid());
    CHECK_FALSE(registry.validate_call(preview_tool, R"({"scope":"process","changes":{"wall_loops":null}})").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("settings_apply_patch"), R"({"scope":"process","changes":{"wall_loops":4}})").valid());
    auto unsupported = preview_tool;
    unsupported.output_schema["format"] = "uri";
    CHECK_THROWS_AS(registry.validate_output(unsupported, settings_preview_result({}, SettingsScope::Process, snapshot)), std::logic_error);
    CHECK(registry.activity_title(*registry.find("settings_apply_patch"), decoded.arguments_json).english.find("wall_loops") != std::string::npos);
}

TEST_CASE("every settings call names its scope, and each scope takes exactly its own target", "[tools][settings]")
{
    const auto& registry = ToolRegistry::instance();
    const auto  valid    = [&](const char* tool, const json& arguments) { return registry.validate_call(*registry.find(tool), arguments.dump()).valid(); };
    const json  changes{{"wall_loops", 3}};

    // No default scope, and no inference from the target.
    CHECK_FALSE(valid("settings_preview_patch", json{{"changes", changes}}));
    CHECK_FALSE(valid("settings_preview_patch", json{{"changes", changes}, {"target", {{"objectId", "1"}}}}));
    CHECK_FALSE(valid("settings_get", json{{"keys", {"wall_loops"}}}));
    CHECK_FALSE(valid("settings_search", json{{"query", "wall"}}));
    CHECK_FALSE(valid("settings_preview_patch", json{{"scope", "project"}, {"changes", changes}}));

    CHECK(valid("settings_preview_patch", json{{"scope", "process"}, {"changes", changes}}));
    CHECK_FALSE(valid("settings_preview_patch", json{{"scope", "process"}, {"target", {{"objectId", "1"}}}, {"changes", changes}}));

    CHECK(valid("settings_preview_patch", json{{"scope", "object"}, {"target", {{"objectId", "1"}}}, {"changes", changes}}));
    CHECK_FALSE(valid("settings_preview_patch", json{{"scope", "object"}, {"changes", changes}}));
    CHECK_FALSE(valid("settings_preview_patch", json{{"scope", "object"}, {"target", {{"preset", "x"}}}, {"changes", changes}}));
    CHECK_FALSE(valid("settings_preview_patch", json{{"scope", "object"}, {"target", {{"objectId", 1}}}, {"changes", changes}}));
    CHECK_FALSE(valid("settings_preview_patch", json{{"scope", "object"}, {"target", {{"objectId", "1"}}}, {"changes", changes}, {"persistAs", "x"}}));

    for (const char* scope : {"filament", "printer"}) {
        CHECK(valid("settings_get", json{{"scope", scope}, {"target", {{"preset", "Fixture"}}}, {"keys", {"x"}}}));
        CHECK(valid("settings_search", json{{"scope", scope}, {"target", {{"preset", "Fixture"}}}, {"query", ""}}));
        CHECK(valid("settings_preview_patch", json{{"scope", scope}, {"target", {{"preset", "Fixture"}}}, {"changes", changes}, {"persistAs", "Fixture - Copy"}}));
        CHECK_FALSE(valid("settings_get", json{{"scope", scope}, {"keys", {"x"}}}));
        CHECK_FALSE(valid("settings_get", json{{"scope", scope}, {"target", {{"preset", ""}}}, {"keys", {"x"}}}));
        CHECK_FALSE(valid("settings_get", json{{"scope", scope}, {"target", {{"preset", "Fixture"}, {"objectId", "1"}}}, {"keys", {"x"}}}));
        CHECK_FALSE(valid("settings_preview_patch", json{{"scope", scope}, {"target", {{"preset", "Fixture"}}}, {"changes", changes}, {"persistAs", ""}}));
    }
    // A search takes no persistAs: it saves nothing.
    CHECK_FALSE(valid("settings_search", json{{"scope", "printer"}, {"target", {{"preset", "Fixture"}}}, {"query", ""}, {"persistAs", "x"}}));

    const auto refused = registry.validate_call(*registry.find("settings_get"), json{{"scope", "printer"}, {"keys", {"x"}}}.dump());
    REQUIRE(refused.error);
    CHECK(refused.error->message == R"(scope printer takes target {"preset": "<name>"}, the preset's exact name.)");
    CHECK(refused.error->message.find("not a string") == std::string::npos);
    // DeepSeek V4 Flash sends the object as JSON text, and sent it again after
    // the message only named its fields.
    const auto text = registry.validate_call(*registry.find("settings_get"),
                                             json{{"scope", "printer"}, {"target", R"({"preset":"Fixture"})"}, {"keys", {"x"}}}.dump());
    REQUIRE(text.error);
    CHECK(text.error->message.find("target must be a JSON object, not a string holding one") != std::string::npos);
}

TEST_CASE("a settings call over its count is refused with the count, not with scope advice", "[tools][registry][validation]")
{
    // JUSPRIN-APP-R, JusPrin 2.0.1: 34 settings in one patch, refused with
    // advice about scope and target that were right, sent again until the
    // turn ended.
    const auto& registry = ToolRegistry::instance();
    json changes = json::object();
    for (int i = 0; i < 34; ++i)
        changes["key_" + std::to_string(i)] = "1";
    const auto patch = registry.validate_call(*registry.find("settings_preview_patch"),
                                              json{{"scope", "process"}, {"changes", changes}}.dump());
    REQUIRE(patch.error);
    CHECK(patch.error->message.find("changes has 34 entries; it takes at most 32.") != std::string::npos);
    CHECK(patch.error->message.find("scope process takes no target") == std::string::npos);

    json keys = json::array();
    for (int i = 0; i < 33; ++i)
        keys.push_back("key_" + std::to_string(i));
    const auto read = registry.validate_call(*registry.find("settings_get"), json{{"scope", "process"}, {"keys", keys}}.dump());
    REQUIRE(read.error);
    CHECK(read.error->message.find("keys has 33 entries; it takes at most 32.") != std::string::npos);

    const auto empty = registry.validate_call(*registry.find("settings_apply_patch"),
                                              json{{"scope", "process"}, {"changes", json::object()}, {"expectedSessionId", "1"},
                                                   {"expectedRevision", 1}}.dump());
    REQUIRE(empty.error);
    CHECK(empty.error->message.find("changes has 0 entries; it takes at least 1.") != std::string::npos);

    // A wrong target still gets the advice, and no count.
    const auto target = registry.validate_call(*registry.find("settings_preview_patch"),
                                               json{{"scope", "process"}, {"target", {{"preset", "x"}}}, {"changes", {{"a", "1"}}}}.dump());
    REQUIRE(target.error);
    CHECK(target.error->message.find("scope process takes no target") != std::string::npos);
    CHECK(target.error->message.find("entries") == std::string::npos);
}

TEST_CASE("a list over its count is refused with the count, naming the list", "[tools][registry][validation]")
{
    // A count the refusal did not name used to be reported to us instead; the
    // model now reads it, so nothing is left to report.
    const auto& registry = ToolRegistry::instance();
    json objects = json::array();
    for (int i = 1; i <= 70; ++i)
        objects.push_back(json{{"objectId", std::to_string(i)}, {"quantity", 2}});
    const auto refused = registry.validate_call(*registry.find("plate_layout"), json{{"sessionId", "1"}, {"objects", objects}}.dump());
    REQUIRE_FALSE(refused.valid());
    CHECK(refused.error->message == "objects has 70 entries; it takes at most 64.");
}

TEST_CASE("output validation understands closed vocabularies and string bounds", "[tools][registry][validation]")
{
    const auto& registry = ToolRegistry::instance();
    // The vocabulary is exercised on a definition built here rather than on a
    // shipped tool: the keywords land before the first catalog row needs them.
    ToolDefinition definition = *registry.find("workspace_inspect");
    definition.output_schema = json{{"type", "object"},
                                    {"properties",
                                     {{"provenance", {{"type", "string"}, {"enum", json::array({"file", "observed"})}}},
                                      {"label", {{"type", "string"}, {"maxLength", 8}}}}},
                                    {"required", json::array({"provenance", "label"})},
                                    {"additionalProperties", false}};

    CHECK(registry.validate_output(definition, json{{"provenance", "observed"}, {"label", "front"}}));
    CHECK_FALSE(registry.validate_output(definition, json{{"provenance", "guessed"}, {"label", "front"}}));
    CHECK_FALSE(registry.validate_output(definition, json{{"provenance", "file"}, {"label", "far too long"}}));
    // Eight bytes, four code points: the bound the producers truncate to is
    // the bound this validator enforces.
    CHECK_FALSE(registry.validate_output(definition, json{{"provenance", "file"}, {"label", "ééééé"}}));
    CHECK(registry.validate_output(definition, json{{"provenance", "file"}, {"label", "éééé"}}));

    // enum is not string-only, and an unsupported keyword is still a defect.
    definition.output_schema["properties"]["provenance"] = json{{"type", "integer"}, {"enum", json::array({1, 2})}};
    CHECK(registry.validate_output(definition, json{{"provenance", 2}, {"label", "front"}}));
    CHECK_FALSE(registry.validate_output(definition, json{{"provenance", 3}, {"label", "front"}}));
    definition.output_schema["properties"]["label"]["format"] = "uri";
    CHECK_THROWS_AS(registry.validate_output(definition, json{{"provenance", 1}, {"label", "front"}}), std::logic_error);
}

TEST_CASE("every word a result can give says whether it needs a sentence beside it", "[tools][registry][validation]")
{
    // A state word that stops the person arrived alone, and the model acted on
    // its own reading of it. A result's word list is written with its words in
    // two groups, and this fails on one that is not.
    for (const ToolDefinition& definition : ToolRegistry::instance().definitions()) {
        std::vector<std::string> problems;
        word_list_problems(definition.output_schema, definition.name, problems);
        for (const std::string& problem : problems)
            FAIL_CHECK(problem);
        // The marking is the app's own: no provider is sent it with the arguments.
        CHECK(definition.input_schema.dump().find("explainedBy") == std::string::npos);
    }
}

TEST_CASE("a result whose word needs a sentence is refused without one", "[tools][registry][validation]")
{
    const auto&           registry = ToolRegistry::instance();
    const ToolDefinition& status   = *registry.find("printer_connection_status");
    json result{{"provider", "bambu"}, {"state", "not_configured"}, {"message", ""}, {"candidates", json::array()},
                {"seen", json::array()}, {"search", {{"state", "listening"}, {"secondsAgo", 3}}}, {"address", ""},
                {"hostType", ""}, {"nozzleMismatch", false}};
    CHECK(registry.validate_output(status, result));

    // A word beside its sentence, then alone, then with an empty one.
    result["search"] = {{"state", "port_taken"}, {"secondsAgo", 3}, {"message", "Another app holds the port."}};
    CHECK(registry.validate_output(status, result));
    result["search"].erase("message");
    CHECK_FALSE(registry.validate_output(status, result));
    result["search"]["message"] = "";
    CHECK_FALSE(registry.validate_output(status, result));
    result["search"] = {{"state", "listening"}, {"secondsAgo", 3}};

    result["state"] = "failed";
    CHECK_FALSE(registry.validate_output(status, result));
    result["message"] = "The printer did not respond within 30 seconds.";
    CHECK(registry.validate_output(status, result));

    result["seen"] = json::array({{{"name", "P1S"}, {"address", "192.168.1.9"}, {"reason", "occupied"}, {"message", ""}}});
    CHECK_FALSE(registry.validate_output(status, result));
    result["seen"][0]["message"] = "P1S at 192.168.1.9 is in LAN mode, but its bind state is not free.";
    CHECK(registry.validate_output(status, result));

    // A yes that needs words.
    result["nozzleMismatch"] = true;
    CHECK_FALSE(registry.validate_output(status, result));
    result["nozzleMessage"] = "The printer reports a 0.6 mm nozzle, and this printer is saved with 0.4 mm.";
    CHECK(registry.validate_output(status, result));
}

TEST_CASE("skill_read takes one skill name and nothing else", "[tools][registry][skills]")
{
    const ToolDefinition& definition = *ToolRegistry::instance().find("skill_read");
    CHECK(ToolRegistry::instance().validate_call(definition, R"({"name":"tune-strength"})").valid());
    CHECK_FALSE(ToolRegistry::instance().validate_call(definition, R"({})").valid());
    CHECK_FALSE(ToolRegistry::instance().validate_call(definition, R"({"name":""})").valid());
    CHECK_FALSE(ToolRegistry::instance().validate_call(definition, R"({"name":7})").valid());
    CHECK_FALSE(ToolRegistry::instance().validate_call(definition, R"({"name":"a","index":true})").valid());
}

TEST_CASE("a setup_record purpose a little over the 60 characters asked for is taken, and one over 120 is refused with its length",
          "[tools][registry][validation]")
{
    // JUSPRIN-APP-A and JUSPRIN-APP-2R: the turn ended on a third refused call
    // with these purposes, 63 and 62 characters. The model was told the length
    // and the limit, and missed by one or two again.
    const ToolRegistry&   registry   = ToolRegistry::instance();
    const ToolDefinition& definition = *registry.find("setup_record");
    for (const char* purpose : {"Orelha decorativa, acabamento perfeito, suporte fácil de soltar",
                                "Suporte de celular de chaveiro, ótima qualidade e logo visível"}) {
        CAPTURE(purpose);
        CHECK(registry.validate_call(definition, nlohmann::json{{"purpose", purpose}}.dump()).valid());
    }
    // Characters, not bytes: 120 accented ones are 240 bytes and fit.
    std::string accented;
    for (int i = 0; i < 120; ++i)
        accented += "é";
    CHECK(registry.validate_call(definition, nlohmann::json{{"purpose", accented}}.dump()).valid());
    // The model is still asked for 60, in the schema and in the refusal.
    CHECK(definition.input_schema["properties"]["purpose"]["maxLength"] == 60);
    const auto refused = registry.validate_call(definition, nlohmann::json{{"purpose", accented + "é"}}.dump());
    REQUIRE_FALSE(refused.valid());
    CHECK(refused.error->message.find("purpose is 121 characters; it takes at most 60.") != std::string::npos);
}

TEST_CASE("an empty printer setup call is refused with the inputs it can take", "[tools][registry][validation]")
{
    // JUSPRIN-APP-2D: the turn ended on a third refused call, a
    // printer_setup_preview with no arguments, while its schema required
    // nothing and the refusal named nothing.
    for (const char* name : {"printer_setup_preview", "printer_setup"}) {
        CAPTURE(name);
        const ToolDefinition& definition = *ToolRegistry::instance().find(name);
        CHECK(definition.input_schema.value("minProperties", 0) == 1);
        const auto refused = ToolRegistry::instance().validate_call(definition, "{}");
        REQUIRE_FALSE(refused.valid());
        CHECK(refused.error->message.find("The call needs at least 1 of ") != std::string::npos);
        CHECK(refused.error->message.find("printerPreset") != std::string::npos);
        CHECK(ToolRegistry::instance().validate_call(definition, R"({"plateType":"Textured PEI Plate"})").valid());
    }
}

TEST_CASE("a refused call is told which rule it broke", "[tools][registry][validation]")
{
    // A refusal that names nothing leaves the model repeating the same call
    // until the reply ends. Each row is a call whose rule lives only in the
    // check, and a word the refusal must name.
    struct Case {
        const char* tool;
        const char* arguments;
        const char* named;
    };
    const Case cases[] = {
        // The real call, three times in one reply, on JusPrin 2.0.1.
        {"plate_layout", R"({"sessionId":"5"})", "arrange"},
        {"plate_layout", R"({"sessionId":"5","objects":[{"objectId":"1","quantity":70}]})", "quantity"},
        {"plate_layout", R"({"sessionId":"5","arrange":{"spacing":5}})", "spacing"},
        {"object_repair", R"({"sessionId":"5","objectId":"abc"})", "objectId"},
        {"view_render", R"({"widthPx":"800"})", "widthPx"},
        {"object_place", R"({"sessionId":"5","objectId":"1","faceDown":"f1","autoOrient":true})", "autoOrient"},
        {"object_merge", R"({"sessionId":"5","objectIds":["1","1"]})", "objectIds"},
        {"export_file", R"({"sessionId":"5","kind":"project_3mf","plateId":"1"})", "plateId"},
        {"calibration_generate", R"({"test":"temperature","start":230})", "end"},
        {"settings_get", R"({"scope":"process","keys":[]})", "keys"},
        // An id past what the app can count to.
        {"object_repair", R"({"sessionId":"5","objectId":"99999999999999999999"})", "objectId"},
        {"object_repair", R"({"sessionId":"123456789012345678901234567890","objectId":"1"})", "sessionId"},
    };
    const ToolRegistry& registry = ToolRegistry::instance();
    for (const Case& c : cases) {
        const auto refused = registry.validate_call(*registry.find(c.tool), c.arguments);
        REQUIRE_FALSE(refused.valid());
        const std::string& message = refused.error->message;
        CAPTURE(c.tool, c.arguments, message);
        CHECK(message.find("registered contract") == std::string::npos);
        CHECK(message.find(c.named) != std::string::npos);
    }
}

TEST_CASE("object_merge refuses an object named twice and a section list takes one", "[tools][registry][validation]")
{
    const ToolRegistry& registry = ToolRegistry::instance();
    const auto          merge    = registry.validate_call(*registry.find("object_merge"), R"({"sessionId":"5","objectIds":["1","2","1"]})");
    REQUIRE_FALSE(merge.valid());
    CHECK(merge.error->message == "objectIds names \"1\" twice; each entry must differ.");
    CHECK(registry.validate_call(*registry.find("object_merge"), R"({"sessionId":"5","objectIds":["1","2"]})").valid());
    // A section asked for twice is read once, so it is not worth a refusal.
    CHECK(registry.validate_call(*registry.find("workspace_inspect"), R"({"sections":["summary","summary"]})").valid());
    CHECK(registry.validate_call(*registry.find("slice_report"), R"({"sections":["summary","summary"]})").valid());
    CHECK(registry.validate_call(*registry.find("object_analyze"), R"({"sessionId":"5","objectId":"1","include":["mesh","mesh"]})").valid());
}

namespace {
// The suite's schemas may leave out type and items, meaning any; the
// registry's always state them. Any is every type, written out, to a depth
// past the suite's deepest value.
nlohmann::json any_value(int depth)
{
    nlohmann::json schema{{"type", nlohmann::json::array({"object", "array", "string", "number", "boolean", "null"})}};
    if (depth > 0)
        schema["items"] = any_value(depth - 1);
    return schema;
}

nlohmann::json with_types(nlohmann::json schema)
{
    if (!schema.contains("type"))
        schema["type"] = any_value(0)["type"];
    if (schema.contains("properties"))
        for (auto& item : schema["properties"].items())
            item.value() = with_types(item.value());
    schema["items"] = schema.contains("items") ? with_types(schema["items"]) : any_value(4);
    if (schema.contains("additionalProperties") && schema["additionalProperties"].is_object())
        schema["additionalProperties"] = with_types(schema["additionalProperties"]);
    return schema;
}
} // namespace

TEST_CASE("the argument check agrees with the official JSON Schema test suite", "[tools][registry][validation]")
{
    // The draft-07 cases for every keyword the registry's schemas use, from
    // tests/data/json_schema_test_suite_draft7.json. A call's verdict comes
    // from this walk, so it is held to the suite a library would be.
    std::ifstream       file(std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/json_schema_test_suite_draft7.json");
    const nlohmann::json suite = nlohmann::json::parse(file);
    ToolDefinition       definition = *ToolRegistry::instance().find("workspace_inspect");
    std::size_t          checked    = 0;
    for (const nlohmann::json& group : suite["groups"]) {
        definition.input_schema = with_types(group["schema"]);
        for (const nlohmann::json& test : group["tests"]) {
            // A whole number written as 1.0 is refused as an integer, as the
            // app always has: the model's numbers are taken as they are written.
            if (test["description"] == "a float with zero fractional part is an integer")
                continue;
            CAPTURE(group["file"], group["description"], test["description"], test["data"]);
            CHECK(ToolRegistry::instance().validate_call(definition, test["data"].dump()).valid() == test["valid"].get<bool>());
            ++checked;
        }
    }
    CHECK(checked > 250);
}
