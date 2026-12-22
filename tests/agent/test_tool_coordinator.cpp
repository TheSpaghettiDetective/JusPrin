// State-machine, idempotency, staleness, and execution
// contract tests for the ToolExecutionCoordinator against the fake
// workspace. Every command outcome is checked in both directions: success
// implies the workspace changed, and refusal or failure implies it did not.
// GUI-free.

#include <catch2/catch_all.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "slic3r/GUI/JusPrin/Agent/ToolExecutionCoordinator.hpp"
#include "slic3r/GUI/JusPrin/Agent/ToolErrors.hpp"
#include "slic3r/GUI/JusPrin/Agent/ToolRegistry.hpp"
#include "slic3r/GUI/JusPrin/Mcp/McpProtocol.hpp"
#include "slic3r/GUI/JusPrin/Workspace/StoredFormat.hpp"
#include "slic3r/GUI/JusPrin/Workspace/Workspace.hpp"
#include "../jusprin_support/CommaLocale.hpp"
#include "../jusprin_support/FakeProductState.hpp"
#include "../jusprin_support/FakeWorkspace.hpp"

#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>

#include "slic3r/GUI/JusPrin/Support/Translate.hpp"

using namespace Slic3r::GUI::JusPrin;
using namespace Slic3r::GUI::JusPrin::Agent;
using nlohmann::json;

namespace {

// A temp path no other test process uses, so two runs at once (ctest -j, or
// two worktrees sharing $TMPDIR) never write or delete each other's files.
// Eight random hex digits: an export's card title quotes the path and is cut
// at kToolLabelLimit, so a whole uuid would push the rest of a title out.
std::filesystem::path unique_temp_path(const std::string& label, const std::string& extension = {})
{
    const std::string random = boost::uuids::to_string(boost::uuids::random_generator()()).substr(0, 8);
    return std::filesystem::temp_directory_path() / ("jusprin-" + label + "-" + random + extension);
}

Workspace::WorkspaceSnapshot one_plate_snapshot()
{
    Workspace::WorkspaceSnapshot snapshot;
    snapshot.setup.project_name = "Coordinator Fixture";

    Workspace::WorkspacePlate plate;
    plate.id     = Workspace::PlateId(Workspace::ProjectSessionId(1), 11);
    plate.name   = "Plate 1";
    plate.active = true;

    Workspace::WorkspaceObject cube;
    cube.id   = Workspace::ObjectId(Workspace::ProjectSessionId(1), 21);
    cube.name = "cube-a";
    cube.instances.push_back({});
    plate.objects = {cube};

    snapshot.plates       = {plate};
    snapshot.active_plate = plate.id;
    return snapshot;
}

struct Harness
{
    Workspace::FakeWorkspace  workspace;
    ToolExecutionCoordinator  coordinator;
    std::vector<ToolActivity> events;
    ToolActivitySubscription  subscription;

    Harness() : workspace(one_plate_snapshot()), coordinator(workspace)
    {
        subscription = coordinator.subscribe([this](const ToolActivity& activity) { events.push_back(activity); });
    }

    Workspace::ObjectId cube_id() const { return workspace.snapshot().plates.at(0).objects.at(0).id; }

    // Every printed copy: plate_layout's quantity adds instances.
    std::size_t object_count() const
    {
        std::size_t count = 0;
        for (const Workspace::WorkspacePlate& plate : workspace.snapshot().plates)
            for (const Workspace::WorkspaceObject& object : plate.objects)
                count += object.instances.size();
        return count;
    }

    // One more copy of the cube: the canonical mutation these tests drive.
    ToolRequest duplicate_cube_request() const
    {
        ToolRequest request;
        request.tool           = "plate_layout";
        request.arguments_json = json{{"sessionId", std::to_string(workspace.snapshot().session.value())},
                                      {"objects", json::array({json{{"objectId", std::to_string(cube_id().value())},
                                                                    {"quantity", object_count() + 1}}})}}
                                     .dump();
        return request;
    }

    void pump_to_completion(const std::string& action_id, int limit = 1000)
    {
        while (!tool_state_terminal(coordinator.find(action_id)->state) && limit-- > 0)
            coordinator.pump();
    }

    std::vector<ToolState> states_of(const std::string& action_id) const
    {
        std::vector<ToolState> states;
        for (const ToolActivity& event : events)
            if (event.action_id == action_id)
                states.push_back(event.state);
        return states;
    }
};

} // namespace

TEST_CASE("an action on the blank project runs with no before-version", "[tools][versions]")
{
    Harness h;
    std::vector<std::string> linked;
    h.coordinator.set_version_callbacks(
        [](const ToolActivity&) { return std::string(); },
        [&linked](const ToolActivity&, const std::string& before) { linked.push_back(before); });
    const std::string id = h.coordinator.submit(h.duplicate_cube_request(), "m-1").action_id;
    h.pump_to_completion(id);
    CHECK(h.coordinator.find(id)->state == ToolState::Succeeded);
    CHECK(linked == std::vector<std::string>{std::string()});
}

TEST_CASE("project mutations are bracketed by durable version callbacks", "[tools][versions]")
{
    Harness harness;
    std::vector<std::string> boundaries;
    harness.coordinator.set_version_callbacks(
        [&boundaries](const ToolActivity& activity) {
            boundaries.push_back("before:" + activity.action_id);
            return std::string("v-before");
        },
        [&boundaries](const ToolActivity& activity, const std::string& before) {
            boundaries.push_back("after:" + before + ":" +
                                 std::string(activity.state == ToolState::Succeeded ? "succeeded" : "failed"));
        });
    harness.coordinator.set_document_boundary_callback([](const ToolActivity&) {
        FAIL("model edits must use version callbacks instead of the document-only boundary");
    });
    const std::string id = harness.coordinator.submit(harness.duplicate_cube_request(), "versioned").action_id;
    harness.pump_to_completion(id);
    CHECK(harness.coordinator.find(id)->state == ToolState::Succeeded);
    const std::vector<std::string> expected{"before:" + id, "after:v-before:succeeded"};
    CHECK(boundaries == expected);
    CHECK(harness.object_count() == 2);

    Harness refused;
    refused.coordinator.set_version_callbacks(
        [](const ToolActivity&) -> std::string { throw std::runtime_error("disk full"); },
        [](const ToolActivity&, const std::string&) { FAIL("no after-version follows a refused before-version"); });
    const std::string refused_id = refused.coordinator.submit(refused.duplicate_cube_request(), "version-refused").action_id;
    refused.pump_to_completion(refused_id);
    CHECK(refused.coordinator.find(refused_id)->state == ToolState::Failed);
    CHECK(refused.coordinator.find(refused_id)->error->message.find("disk full") != std::string::npos);
    CHECK(refused.object_count() == 1);
}

TEST_CASE("a tool whose own code throws ends failed once, with the error, and runs no more", "[tools][errors]")
{
    // workspace_inspect's plan section needs the product state this
    // coordinator was never given: the handler throws.
    Harness h;
    const std::string id = h.coordinator.submit({"workspace_inspect", json{{"sections", json::array({"plan"})}}.dump()}, "m-1").action_id;
    REQUIRE_NOTHROW(h.pump_to_completion(id));
    const ToolActivity* failed = h.coordinator.find(id);
    REQUIRE(failed->state == ToolState::Failed);
    REQUIRE(failed->error.has_value());
    // "failed" is the code the host reports, silently, as the app's own.
    CHECK(failed->error->code == "failed");
    CHECK(failed->error->message.find("no product state") != std::string::npos);
    const auto announced = std::count_if(h.events.begin(), h.events.end(), [&id](const ToolActivity& event) {
        return event.action_id == id && event.state == ToolState::Failed;
    });
    CHECK(announced == 1);
    REQUIRE_NOTHROW(h.coordinator.pump());
    CHECK(h.coordinator.find(id)->state == ToolState::Failed);
}

TEST_CASE("a call that fails, and whose save after it fails too, ends as a failed save with both errors", "[tools][versions]")
{
    Harness h;
    h.coordinator.set_version_callbacks(
        [](const ToolActivity&) { return std::string("v-before"); },
        [](const ToolActivity&, const std::string&) { throw std::runtime_error("disk full"); });
    ToolRequest request = h.duplicate_cube_request();
    request.arguments_json = json{{"sessionId", std::to_string(h.workspace.snapshot().session.value())},
                                  {"objects", json::array({json{{"objectId", "999999999"}, {"quantity", 2}}})}}.dump();
    const std::string id = h.coordinator.submit(request, "m-1").action_id;
    h.pump_to_completion(id);
    const ToolActivity* failed = h.coordinator.find(id);
    REQUIRE(failed->error.has_value());
    // The failed save is the app's own, so it takes the code the host
    // reports; the call's own failure stays in the message.
    CHECK(failed->error->code == "local_save_failed");
    CHECK(failed->error->message.find("The project also could not be saved") > 0);
    CHECK(failed->error->message.find("The change was made") == std::string::npos);
    CHECK(failed->error->message.find("The project also could not be saved: disk full.") != std::string::npos);
}

TEST_CASE("a change whose save fails is announced once, as failed, and never changes after", "[tools][versions]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    h.coordinator.set_version_callbacks(
        [](const ToolActivity&) { return std::string("v-before"); },
        [](const ToolActivity&, const std::string&) { throw std::runtime_error("disk full"); });
    h.coordinator.set_document_boundary_callback([](const ToolActivity&) { throw std::runtime_error("disk full"); });

    // A model edit saved by the version callbacks, or a document-only
    // action saved by the document boundary.
    const bool document_only = GENERATE(false, true);
    CAPTURE(document_only);
    const ToolRequest request = document_only ? ToolRequest{"setup_record", json{{"purpose", "A bracket"}}.dump()} :
                                                h.duplicate_cube_request();
    const std::string id = h.coordinator.submit(request, "m-1").action_id;
    h.pump_to_completion(id);
    std::vector<ToolActivity> terminal;
    for (const ToolActivity& event : h.events)
        if (event.action_id == id && tool_state_terminal(event.state))
            terminal.push_back(event);
    REQUIRE(terminal.size() == 1);
    CHECK(terminal.front().state == ToolState::Failed);
    REQUIRE(terminal.front().error);
    CHECK(terminal.front().error->code == "local_save_failed");
    CHECK(terminal.front().error->message.find("could not be saved: disk full.") != std::string::npos);
    // The record keeps the outcome its subscribers were told.
    const ToolActivity& stored = *h.coordinator.find(id);
    CHECK(stored.state == terminal.front().state);
    CHECK(stored.error->code == terminal.front().error->code);
    CHECK(stored.result_json == terminal.front().result_json);
    // The change itself was made; only the save failed.
    if (!document_only)
        CHECK(h.object_count() == 2);
}

TEST_CASE("a save the system refuses around a change fails like any other, with the system's reason", "[tools][versions]")
{
    Harness h;
    const bool before = GENERATE(true, false);
    CAPTURE(before);
    h.coordinator.set_version_callbacks(
        [before](const ToolActivity&) {
            if (before)
                throw Workspace::SaveRefused("/projects: Permission denied");
            return std::string("v-before");
        },
        [](const ToolActivity&, const std::string&) { throw Workspace::SaveRefused("/projects: Permission denied"); });
    const std::string id = h.coordinator.submit(h.duplicate_cube_request(), "m-1").action_id;
    h.pump_to_completion(id);
    const ToolActivity* refused = h.coordinator.find(id);
    REQUIRE(refused->error.has_value());
    CHECK(refused->error->code == "local_save_failed");
    CHECK(refused->error->message.find("Permission denied") != std::string::npos);
    CHECK(h.object_count() == (before ? 1 : 2));
}

TEST_CASE("Settings tools share terminal activities across adapters and return atomic results", "[tools][settings][mcp]")
{
    Harness h;
    std::vector<ToolActivity> external;
    auto sub = h.coordinator.subscribe([&](const auto& a) { if (tool_state_terminal(a.state)) external.push_back(a); });
    const auto initial = h.workspace.snapshot();
    const auto read_id = h.coordinator.submit({"settings_get", R"({"scope":"process","keys":["wall_loops","sparse_infill_density"]})"}, "read").action_id;
    h.pump_to_completion(read_id);
    REQUIRE(h.coordinator.find(read_id)->state == ToolState::Succeeded);
    const auto apply_id = h.coordinator.submit({"settings_apply_patch", json{{"scope", "process"}, {"changes", {{"wall_loops", 4}, {"sparse_infill_density", "25%"}}},
        {"expectedSessionId", std::to_string(initial.session.value())}, {"expectedRevision", initial.revision}}.dump()}, "mcp", {}, ToolSource::Mcp).action_id;
    h.pump_to_completion(apply_id);
    const auto activity = *h.coordinator.find(apply_id);
    REQUIRE(activity.state == ToolState::Succeeded);
    const auto result = json::parse(activity.result_json);
    REQUIRE(result["applied"] == true);
    REQUIRE(result["changes"].size() == 2);
    REQUIRE(result["projectUndo"] == false);
    REQUIRE_FALSE(result.contains("presetDirty"));
    REQUIRE(result["scope"] == "process");
    REQUIRE(result["presetName"] == "Fixture process");
    REQUIRE(result["savedAs"] == "");
    REQUIRE(result["revision"] == initial.revision + 1);
    REQUIRE(external.back().result_json == h.events.back().result_json);
    REQUIRE(Mcp::activity_result(activity, h.workspace.snapshot())["structuredContent"] == result);
}

TEST_CASE("coordinator policy comes from the registry", "[tools][policy][registry]")
{
    Harness harness;
    const ToolActivity& duplicate = harness.coordinator.submit(harness.duplicate_cube_request(), "hostile-caller");
    CHECK(duplicate.action_class == ActionClass::Mutation);
    CHECK(duplicate.title == "Lay out: cube-a x2");

    const ToolActivity& inspect = harness.coordinator.submit(ToolRequest{"workspace_inspect", "{}"}, "read-caller");
    CHECK(inspect.action_class == ActionClass::ReadOnly);
}

TEST_CASE("coordinator rejects hostile call metadata before a submitted call runs", "[tools][policy][registry]")
{
    Harness harness;
    ToolRequest request = harness.duplicate_cube_request();
    json arguments = json::parse(request.arguments_json);
    arguments["actionClass"] = "read_only";
    request.arguments_json = arguments.dump();

    const ToolActivity& rejected = harness.coordinator.submit(request, "hostile-caller");
    CHECK(rejected.action_class == ActionClass::Mutation);
    CHECK(rejected.state == ToolState::Failed);
    REQUIRE(rejected.error);
    CHECK(rejected.error->code == "invalid_arguments");
    CHECK(harness.object_count() == 1);
}

TEST_CASE("activity subscriptions coexist and unsubscribe independently", "[tools][subscriptions]")
{
    Workspace::FakeWorkspace workspace(one_plate_snapshot());
    ToolExecutionCoordinator coordinator(workspace);
    std::vector<ToolState> first;
    std::vector<ToolState> second;
    int self_notifications = 0;
    ToolActivitySubscription first_subscription =
        coordinator.subscribe([&](const ToolActivity& activity) { first.push_back(activity.state); });
    ToolActivitySubscription second_subscription =
        coordinator.subscribe([&](const ToolActivity& activity) { second.push_back(activity.state); });
    ToolActivitySubscription self_subscription;
    self_subscription = coordinator.subscribe([&](const ToolActivity&) {
        ++self_notifications;
        self_subscription.reset();
    });

    const ToolActivity& submitted = coordinator.submit(ToolRequest{"workspace_inspect", "{}"}, "m-1");
    const std::string action_id = submitted.action_id;
    while (!tool_state_terminal(coordinator.find(action_id)->state))
        coordinator.pump();
    CHECK(first == second);
    REQUIRE(first.back() == ToolState::Succeeded);
    CHECK(self_notifications == 1);

    const std::size_t first_before = first.size();
    first_subscription.reset();
    const ToolActivity& next = coordinator.submit(ToolRequest{"workspace_inspect", "{}"}, "m-2");
    const std::string next_id = next.action_id;
    while (!tool_state_terminal(coordinator.find(next_id)->state))
        coordinator.pump();
    CHECK(first.size() == first_before);
    CHECK(second.size() > first.size());
}

TEST_CASE("cancellation stops an action before anything durable happens", "[tools][lifecycle]")
{
    Harness harness;
    const std::size_t objects_before = harness.object_count();

    SECTION("before the execution tick") {
        const std::string action_id = harness.coordinator.submit(harness.duplicate_cube_request(), "m-2").action_id;
        REQUIRE(harness.coordinator.cancel(action_id));
        CHECK(harness.coordinator.find(action_id)->state == ToolState::Cancelled);
    }

    SECTION("while running, before the execution tick") {
        const std::string action_id =
            harness.coordinator.submit(harness.duplicate_cube_request(), "m-2", ToolExecutionPacing{10}).action_id;
        harness.coordinator.pump();
        harness.coordinator.pump();
        REQUIRE(harness.coordinator.find(action_id)->state == ToolState::Running);
        CHECK(harness.coordinator.find(action_id)->progress_current > 0);
        REQUIRE(harness.coordinator.cancel(action_id));
        CHECK(harness.coordinator.find(action_id)->state == ToolState::Cancelled);
    }

    for (int i = 0; i < 20; ++i)
        harness.coordinator.pump();
    CHECK(harness.object_count() == objects_before);
    CHECK_FALSE(harness.workspace.snapshot().can_undo);
}

// JUSPRIN-APP-2X: on Windows, opening the browser for issue_report_open let the
// app handle its timer while the call was still running. Each tick pumped the
// tools again and started the same call inside itself, nine times, until the
// stack overflowed.
TEST_CASE("a pump while a call runs starts nothing, and the call runs once", "[tools][lifecycle]")
{
    Harness harness;
    int     runs  = 0;
    int     depth = 0;
    int     most  = 0;
    harness.coordinator.set_extension_executor([&](ToolHandler, const ToolActivity&) {
        ++runs;
        most = std::max(most, ++depth);
        // What the browser's launch did on that PC: the app's timer fired.
        for (int tick = 0; tick < 3; ++tick)
            harness.coordinator.pump();
        --depth;
        ToolExecutionCoordinator::ExtensionResult result;
        result.handled     = true;
        result.result_json = json{{"state", "opened"}}.dump();
        return result;
    });
    const json        arguments{{"title", "Connection fails"}, {"body", "The printer refused the test."}};
    const std::string first  = harness.coordinator.submit(ToolRequest{"issue_report_open", arguments.dump()}, "m-2").action_id;
    const std::string second = harness.coordinator.submit(ToolRequest{"issue_report_open", arguments.dump()}, "m-2").action_id;

    harness.coordinator.pump();
    CHECK(runs == 1);
    CHECK(most == 1);
    CHECK(harness.coordinator.find(first)->state == ToolState::Succeeded);
    // The next call waits for a pump of its own.
    CHECK(harness.coordinator.find(second)->state == ToolState::Running);
    harness.coordinator.pump();
    CHECK(runs == 2);
    CHECK(most == 1);
    CHECK(harness.coordinator.find(second)->state == ToolState::Succeeded);
}

TEST_CASE("a call its surface leaves pending runs once and ends with the outcome it is given", "[tools][lifecycle]")
{
    // A surface's tool whose work goes on in a Job: the call stays running
    // while it does, and its outcome is announced once, when the Job ends it.
    Harness harness;
    int     runs = 0;
    harness.coordinator.set_extension_executor([&runs](ToolHandler, const ToolActivity&) {
        ++runs;
        ToolExecutionCoordinator::ExtensionResult result;
        result.handled = true;
        result.pending = true;
        return result;
    });
    const std::string action_id = harness.coordinator.submit(ToolRequest{"printer_connection_status", "{}"}, "m-2").action_id;
    for (int i = 0; i < 5; ++i)
        harness.coordinator.pump();
    CHECK(runs == 1);
    CHECK(harness.coordinator.find(action_id)->state == ToolState::Running);
    CHECK(harness.coordinator.any_running());

    ToolExecutionCoordinator::ExtensionResult outcome;
    outcome.handled     = true;
    outcome.result_json = json{{"state", "heard"}}.dump();
    REQUIRE(harness.coordinator.finish_pending(action_id, outcome));
    CHECK(harness.coordinator.find(action_id)->state == ToolState::Succeeded);
    CHECK(json::parse(harness.coordinator.find(action_id)->result_json) == json{{"state", "heard"}});
    CHECK(harness.states_of(action_id) == std::vector<ToolState>{ToolState::Running, ToolState::Succeeded});
    // Ended once: a second outcome is not taken.
    CHECK_FALSE(harness.coordinator.finish_pending(action_id, outcome));

    SECTION("a cancelled call is not finished by its Job") {
        const std::string cancelled = harness.coordinator.submit(ToolRequest{"printer_connection_status", "{}"}, "m-3").action_id;
        harness.coordinator.pump();
        REQUIRE(harness.coordinator.cancel(cancelled));
        CHECK_FALSE(harness.coordinator.finish_pending(cancelled, outcome));
        CHECK(harness.coordinator.find(cancelled)->state == ToolState::Cancelled);
    }
    SECTION("a Job's error fails the call") {
        const std::string failing = harness.coordinator.submit(ToolRequest{"printer_connection_status", "{}"}, "m-3").action_id;
        harness.coordinator.pump();
        ToolExecutionCoordinator::ExtensionResult refused;
        refused.handled = true;
        refused.error   = ToolError{"failed", "It went wrong."};
        REQUIRE(harness.coordinator.finish_pending(failing, refused));
        CHECK(harness.coordinator.find(failing)->state == ToolState::Failed);
        CHECK(harness.coordinator.find(failing)->error->message == "It went wrong.");
    }
    SECTION("a waiting call is retitled, and lists the app's dialogs only from when its own work runs") {
        const std::string waiting = harness.coordinator.submit(ToolRequest{"printer_connection_status", "{}"}, "m-3").action_id;
        harness.coordinator.pump();
        // The person may be using the app while the call waits for them.
        harness.workspace.dialog_opened({"Theirs", "A dialog the person opened.", {"ok"}, "ok"});
        REQUIRE(harness.coordinator.retitle_pending(waiting, {"Checking Workshop", "Checking Workshop"}));
        CHECK(harness.events.back().title == "Checking Workshop");
        CHECK(harness.events.back().state == ToolState::Running);
        REQUIRE(harness.coordinator.answer_dialogs_while_pending(waiting));
        harness.workspace.dialog_opened({"Connect failed", "Incorrect password.", {"ok"}, "ok"});
        REQUIRE(harness.coordinator.finish_pending(waiting, outcome));
        const json dialogs = json::parse(harness.coordinator.find(waiting)->app_dialogs_json);
        REQUIRE(dialogs.at("items").size() == 1);
        CHECK(dialogs.dump().find("Incorrect password.") != std::string::npos);
        // A call that no longer waits has no title or dialogs to change.
        CHECK_FALSE(harness.coordinator.retitle_pending(waiting, {"Again", "Again"}));
        CHECK_FALSE(harness.coordinator.answer_dialogs_while_pending(waiting));
        // Nothing is listening for it any more.
        harness.workspace.dialog_opened({"Later", "After the call.", {"ok"}, "ok"});
        CHECK(harness.coordinator.find(waiting)->app_dialogs_json == dialogs.dump());
    }
    SECTION("a call the project took with it is not finished") {
        const std::string gone = harness.coordinator.submit(ToolRequest{"printer_connection_status", "{}"}, "m-3").action_id;
        harness.coordinator.pump();
        harness.coordinator.clear();
        CHECK_FALSE(harness.coordinator.finish_pending(gone, outcome));
    }
}

TEST_CASE("an execution failure is reported and changes nothing", "[tools][failure]")
{
    Harness harness;
    const std::size_t objects_before = harness.object_count();

    ToolRequest request = harness.duplicate_cube_request();
    request.arguments_json =
        json{{"sessionId", std::to_string(harness.workspace.snapshot().session.value())},
             {"objects", json::array({json{{"objectId", "999999999"}, {"quantity", 2}}})}}.dump();
    const std::string action_id = harness.coordinator.submit(request, "m-2").action_id;
    harness.pump_to_completion(action_id);

    const ToolActivity* failed = harness.coordinator.find(action_id);
    REQUIRE(failed->state == ToolState::Failed);
    REQUIRE(failed->error.has_value());
    CHECK(failed->error->code == "not_found");
    CHECK(harness.object_count() == objects_before);
    CHECK_FALSE(harness.workspace.snapshot().can_undo);
    // A failed execution is terminal for the action; no retry can re-run it.
}

TEST_CASE("a read-only action runs", "[tools][policy]")
{
    Harness harness;
    REQUIRE(harness.workspace.select_object(harness.cube_id()).succeeded());

    ToolRequest request;
    request.tool           = "workspace_inspect";
    request.arguments_json = "{}";

    const std::string action_id = harness.coordinator.submit(request, "m-2").action_id;
    const ToolActivity* started = harness.coordinator.find(action_id);
    CHECK(started->state == ToolState::Running);

    harness.pump_to_completion(action_id);
    const ToolActivity* done = harness.coordinator.find(action_id);
    REQUIRE(done->state == ToolState::Succeeded);
    const json result = json::parse(done->result_json);
    CHECK(result["selection"]["items"] == json::array({std::to_string(harness.cube_id().value())}));
    CHECK_FALSE(harness.workspace.snapshot().can_undo);
}

TEST_CASE("the executed change participates in the authoritative history", "[tools][history]")
{
    Harness harness;
    const std::size_t objects_before = harness.object_count();

    const std::string action_id = harness.coordinator.submit(harness.duplicate_cube_request(), "m-2").action_id;
    harness.pump_to_completion(action_id);
    REQUIRE(harness.coordinator.find(action_id)->state == ToolState::Succeeded);
    REQUIRE(harness.object_count() == objects_before + 1);

    REQUIRE(harness.workspace.undo().succeeded());
    CHECK(harness.object_count() == objects_before);
    REQUIRE(harness.workspace.redo().succeeded());
    CHECK(harness.object_count() == objects_before + 1);
}

TEST_CASE("an unknown tool fails cleanly", "[tools][failure]")
{
    Harness harness;
    ToolRequest request;
    request.tool           = "launch_missiles";
    request.arguments_json = "{}";

    const std::string action_id = harness.coordinator.submit(request, "m-2").action_id;
    harness.pump_to_completion(action_id);
    const ToolActivity* failed = harness.coordinator.find(action_id);
    REQUIRE(failed->state == ToolState::Failed);
    CHECK(failed->error->code == "unknown_tool");
}

TEST_CASE("object_import resolves an attachment ID and adds an object", "[tools][import]")
{
    Harness harness;

    // A stand-in for the stored blob the host would have written.
    const std::filesystem::path model = unique_temp_path("coordinator-import", ".stl");
    std::ofstream(model, std::ios::binary) << "solid cube\nendsolid cube\n";
    harness.coordinator.set_model_file_resolver([&](const std::string&) {
        return ToolExecutionCoordinator::FoundFile{model.string(), {}, {}};
    });

    ToolRequest request;
    request.tool           = "object_import";
    request.arguments_json = json{{"sessionId", std::to_string(harness.workspace.snapshot().session.value())},
                                  {"attachmentId", "a-1"}}
                                 .dump();

    const std::size_t   before   = harness.object_count();
    const ToolActivity& submitted = harness.coordinator.submit(request, "m-1");
    harness.pump_to_completion(submitted.action_id);

    CHECK(harness.coordinator.find(submitted.action_id)->state == ToolState::Succeeded);
    CHECK(harness.object_count() == before + 1);
    const json result = json::parse(harness.coordinator.find(submitted.action_id)->result_json);
    CHECK(result["objectIds"].size() == 1);

    std::filesystem::remove(model);
}

TEST_CASE("object_import fails with the host's own reason when it has no file", "[tools][import]")
{
    Harness harness;
    harness.coordinator.set_model_file_resolver([](const std::string& id) {
        return ToolExecutionCoordinator::FoundFile{{}, "invalid_arguments", "Nothing here is " + id + "."};
    });

    ToolRequest request;
    request.tool           = "object_import";
    request.arguments_json = json{{"sessionId", std::to_string(harness.workspace.snapshot().session.value())},
                                  {"attachmentId", "a-404"}}
                                 .dump();

    const std::size_t   before   = harness.object_count();
    const ToolActivity& submitted = harness.coordinator.submit(request, "m-1");
    harness.pump_to_completion(submitted.action_id);

    CHECK(harness.coordinator.find(submitted.action_id)->state == ToolState::Failed);
    // The fix is in the call or with the person, as when the tool was not
    // offered without an attachment ("unknown_tool"): nothing to read again.
    CHECK(harness.coordinator.find(submitted.action_id)->error->code == "invalid_arguments");
    CHECK(harness.coordinator.find(submitted.action_id)->error->message == "Nothing here is a-404.");
    CHECK(harness.object_count() == before);
}

TEST_CASE("chat deletion forgets only terminal activities", "[tools][conversations]")
{
    Harness harness;
    const auto first = harness.coordinator.submit(harness.duplicate_cube_request(), "chat-message").action_id;
    CHECK_THROWS_AS(harness.coordinator.forget_terminal_activities({"chat-message"}), std::logic_error);
    harness.pump_to_completion(first);
    const auto other = harness.coordinator.submit(harness.duplicate_cube_request(), "other-chat").action_id;
    harness.coordinator.forget_terminal_activities({"chat-message"});
    CHECK(harness.coordinator.find(first) == nullptr);
    REQUIRE(harness.coordinator.find(other));
    CHECK(harness.coordinator.find(other)->state == ToolState::Running);
}

TEST_CASE("the purpose and plan are recorded without moving the revision", "[tools][intent][plan]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    h.coordinator.set_version_callbacks(
        [](const ToolActivity&) -> std::string {
            FAIL("document-only actions must not pin a model checkpoint");
            return {};
        },
        [](const ToolActivity&, const std::string&) {
            FAIL("document-only actions must not record a model-version operation");
        });
    std::vector<std::string> document_boundaries;
    h.coordinator.set_document_boundary_callback([&document_boundaries](const ToolActivity& activity) {
        document_boundaries.push_back(activity.action_id);
    });
    const auto& registry = ToolRegistry::instance();

    auto call = [&h](const char* tool, json arguments) -> const ToolActivity& {
        return h.coordinator.submit({tool, arguments.dump()}, "m-1");
    };

    // The plan is the agent's own words, recorded under the purpose it
    // serves, and one pump takes it to a result.
    const std::string plan_action = call("setup_record", json{{"purpose", "A display bracket"},
                                                              {"headline", "Protect the visible face"},
                                                              {"decisions", json::array({json{{"topic", "orientation"},
                                                                                              {"statement", "Front face down."},
                                                                                              {"alternative", "Flat: faster, visible seam."}}})},
                                                              {"unverified", json::array({"PLA on a smooth plate"})}})
                                        .action_id;
    h.coordinator.pump();
    REQUIRE(h.coordinator.find(plan_action)->state == ToolState::Succeeded);
    const auto writes_after_plan = store.writes;
    const auto plan_result = json::parse(h.coordinator.find(plan_action)->result_json);
    CHECK(plan_result["plan"]["headline"] == "Protect the visible face");
    CHECK(plan_result["plan"]["decisions"][0]["alternative"] == "Flat: faster, visible seam.");
    CHECK(plan_result["projectUndo"] == false);
    CHECK(registry.validate_output(*registry.find("setup_record"), plan_result));

    // The activity says what the agent recorded.
    const std::string purpose_action = call("setup_record", json{{"purpose", "A display bracket for the hall"}}).action_id;
    CHECK(h.coordinator.find(purpose_action)->state == ToolState::Running);
    CHECK(h.coordinator.find(purpose_action)->title == "Record what this print is for: A display bracket for the hall");
    CHECK(store.writes == writes_after_plan); // execution has not run yet
    h.coordinator.pump();
    REQUIRE(h.coordinator.find(purpose_action)->state == ToolState::Succeeded);
    const auto purpose_result = json::parse(h.coordinator.find(purpose_action)->result_json);
    CHECK(registry.validate_output(*registry.find("setup_record"), purpose_result));
    CHECK(purpose_result["purposeAfter"] == json{{"purpose", "A display bracket for the hall"}});
    // A call with no plan keeps the one pinned before.
    CHECK(purpose_result["plan"]["headline"] == "Protect the visible face");

    // The plan is readable back through the one read, and neither call moved
    // the revision: a queued settings change would still be valid.
    const auto before_revision = h.workspace.snapshot().revision;
    const std::string read = call("workspace_inspect", json{{"sections", json::array({"plan"})}}).action_id;
    h.coordinator.pump();
    const auto sections = json::parse(h.coordinator.find(read)->result_json);
    CHECK(registry.validate_output(*registry.find("workspace_inspect"), sections));
    CHECK(sections["plan"]["unverified"] == json::array({"PLA on a smooth plate"}));
    CHECK_FALSE(sections.contains("projectName")); // the summary was not asked for
    CHECK(h.workspace.snapshot().revision == before_revision);
    CHECK(document_boundaries == std::vector<std::string>{plan_action, purpose_action});
}

TEST_CASE("setup_record says what it did to the purpose and which setup was in force", "[tools][intent]")
{
    Workspace::WorkspaceSnapshot fixture = one_plate_snapshot();
    fixture.setup.printer_preset  = "Bambu Lab X1 Carbon 0.4 nozzle";
    fixture.setup.filament_preset = "Bambu PLA Basic @BBL X1C";
    fixture.plates[0].bed_type    = "Textured PEI Plate";
    Workspace::FakeWorkspace workspace(fixture);
    ToolExecutionCoordinator coordinator(workspace);
    FakeProductState         store;
    coordinator.set_product_state(&store);
    const auto& registry = ToolRegistry::instance();
    const auto  submit   = [&](const json& arguments, const std::string& message_id = "m-1") {
        const std::string action = coordinator.submit({"setup_record", arguments.dump()}, message_id).action_id;
        coordinator.pump();
        return coordinator.find(action);
    };
    const auto record = [&](const json& arguments) {
        const ToolActivity* activity = submit(arguments);
        REQUIRE(activity->state == ToolState::Succeeded);
        const json result = json::parse(activity->result_json);
        CHECK(registry.validate_output(*registry.find("setup_record"), result));
        return result;
    };
    const json in_force{{"printerPreset", "Bambu Lab X1 Carbon 0.4 nozzle"},
                        {"filamentPreset", "Bambu PLA Basic @BBL X1C"},
                        {"processPreset", "Fixture process"},
                        {"plateType", "Textured PEI Plate"}};

    // The first purpose: what it is, and the setup chosen before it existed,
    // which the app keeps to tell later whether the setup has changed since.
    const json first = record({{"purpose", "A strong hook"}});
    CHECK(first["purposeChange"] == "first");
    CHECK_FALSE(first.contains("purposeBefore"));
    CHECK(first["purposeAfter"] == json{{"purpose", "A strong hook"}});
    CHECK(first["setupInForce"] == in_force);
    CHECK(store.purpose_setup() == in_force);
    // No plan yet: the result says so rather than leaving it out.
    CHECK(first["plan"]["headline"] == "");

    // The same purpose again says so and leaves the setup the purpose was
    // recorded under as it was.
    store.set_purpose_setup(json{{"printerPreset", "kept"}});
    const json repeated = record({{"purpose", "A strong hook"}});
    CHECK(repeated["purposeChange"] == "unchanged");
    CHECK_FALSE(repeated.contains("purposeBefore"));
    CHECK_FALSE(repeated.contains("purposeAfter"));
    CHECK(repeated["setupInForce"] == in_force);
    CHECK(store.purpose_setup() == json{{"printerPreset", "kept"}});

    // A call that restates the purpose to change the plan is no new purpose.
    const json planned = record({{"purpose", "A strong hook"},
                                 {"headline", "Four walls and gyroid infill for strength"}});
    CHECK(planned["purposeChange"] == "unchanged");
    CHECK(planned["plan"]["headline"] == "Four walls and gyroid infill for strength");
    CHECK(store.purpose_setup() == json{{"printerPreset", "kept"}});

    // A call that leaves the purpose out keeps the one recorded: the plan
    // changes, the purpose and the setup it was recorded under do not.
    const json restated = record({{"headline", "Four walls and gyroid infill for strength"},
                                  {"unverified", json::array({"The hook sees no more than 5 kg"})}});
    CHECK(restated["purposeChange"] == "unchanged");
    CHECK_FALSE(restated.contains("purposeAfter"));
    CHECK(restated["plan"]["unverified"] == json::array({"The hook sees no more than 5 kg"}));
    CHECK(store.setup_title("m-1") == "A strong hook");
    CHECK(store.purpose_setup() == json{{"printerPreset", "kept"}});

    // A changed purpose: before and after, and the setup recorded again
    // under it. The plan it did not mention is kept.
    const json changed = record({{"purpose", "A hook for a wet bathroom"}});
    CHECK(changed["purposeChange"] == "changed");
    CHECK(changed["purposeBefore"] == json{{"purpose", "A strong hook"}});
    CHECK(changed["purposeAfter"] == json{{"purpose", "A hook for a wet bathroom"}});
    CHECK(changed["plan"]["headline"] == "Four walls and gyroid infill for strength");
    CHECK(store.purpose_setup() == in_force);

    // A title the chat refuses records nothing, the plan included.
    const ToolActivity* refused = submit({{"purpose", "two\nlines"},
                                          {"headline", "Never recorded"}});
    CHECK(refused->state == ToolState::Failed);
    // The limit the model is told is the one its schema states.
    CHECK(refused->error->message == "purpose must be one line of up to 60 characters, and not blank.");
    CHECK(store.plan().headline == "Four walls and gyroid infill for strength");

    // A call from no chat records nothing.
    store.chatless_messages.insert("m-outside");
    CHECK(submit({{"purpose", "Someone else's words"}}, "m-outside")->state == ToolState::Failed);
}

TEST_CASE("setup_record records a plan before there is a purpose, and infers none", "[tools][intent]")
{
    Workspace::FakeWorkspace workspace(one_plate_snapshot());
    ToolExecutionCoordinator coordinator(workspace);
    FakeProductState         store;
    coordinator.set_product_state(&store);
    const ToolActivity& activity = coordinator.submit({"setup_record", json{{"headline", "Fine layers for the lettering"}}.dump()}, "m-1");
    CHECK(activity.title == "Record the plan: Fine layers for the lettering");
    const std::string action = activity.action_id;
    coordinator.pump();
    REQUIRE(coordinator.find(action)->state == ToolState::Succeeded);
    const json result = json::parse(coordinator.find(action)->result_json);
    CHECK(ToolRegistry::instance().validate_output(*ToolRegistry::instance().find("setup_record"), result));
    CHECK(result["purposeChange"] == "unchanged");
    CHECK_FALSE(result.contains("purposeAfter"));
    CHECK(result["plan"]["headline"] == "Fine layers for the lettering");
    CHECK(store.setup_title("m-1") == "");
    CHECK(store.purpose_setup().empty());
}

TEST_CASE("setup_record refuses a call with neither purpose nor headline, a nested plan, or a plan without a headline", "[tools][intent]")
{
    const auto& registry = ToolRegistry::instance();
    const ToolDefinition& definition = *registry.find("setup_record");
    CHECK(registry.validate_call(definition, json{{"purpose", "A hook"}}.dump()).valid());
    // The purpose is optional: left out, the recorded one is kept.
    CHECK(registry.validate_call(definition, json{{"headline", "Flat"}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json::object().dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"unverified", json::array({"The spool is PETG"})}}.dump()).valid());
    // Requirement fields were removed on 2026-10-25: nothing confirmed them,
    // and they came back to the model as the person's facts.
    CHECK_FALSE(registry.validate_call(definition, json{{"purpose", "A hook"},
                                                        {"fields", json::array({json{{"field", "material"},
                                                                                     {"value", "PETG"}}})}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"purpose", ""}}.dump()).valid());
    CHECK(registry.validate_call(definition, json{{"purpose", "A hook"}, {"headline", "Flat"}}.dump()).valid());
    // The plan is flat beside the purpose; a nested plan, or a plan's parts
    // without its headline, is no plan.
    CHECK_FALSE(registry.validate_call(definition, json{{"purpose", "A hook"}, {"plan", {{"headline", "Flat"}}}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"purpose", "A hook"}, {"plan", "{\"headline\":\"Flat\"}"}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"purpose", "A hook"}, {"risks", json::array({"Warping"})}}.dump()).valid());
    // What the plan takes as true without checking is plain sentences, never
    // objects, and has its own name: "assumptions" is gone.
    CHECK(registry.validate_call(definition, json{{"purpose", "A hook"}, {"headline", "Flat"},
                                                  {"unverified", json::array({"The spool is PETG"})}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"purpose", "A hook"}, {"headline", "Flat"},
                                                        {"unverified", json::array({json{{"field", "material"}, {"value", "PETG"},
                                                                                         {"assumed", true}}})}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"purpose", "A hook"}, {"headline", "Flat"},
                                                        {"assumptions", json::array({"The spool is PETG"})}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"purpose", "A hook"}, {"headline", ""}}.dump()).valid());
}

TEST_CASE("workspace_inspect without sections is what it always was", "[tools][inspect]")
{
    Harness h;
    const std::string action = h.coordinator.submit({"workspace_inspect", "{}"}, "m-1").action_id;
    h.coordinator.pump();
    const auto result = json::parse(h.coordinator.find(action)->result_json);
    CHECK(result.contains("projectName"));
    CHECK(result.contains("plates"));
    CHECK(result.contains("history"));
    CHECK_FALSE(result.contains("intent"));
    CHECK_FALSE(result.contains("plan"));

    // Every app host gives the coordinator a store, so reading those
    // sections without one is a broken invariant: the app's own failure, which
    // ends the call as failed, under the code the host reports.
    const std::string broken = h.coordinator.submit({"workspace_inspect", R"({"sections":["plan"]})"}, "m-2").action_id;
    REQUIRE_NOTHROW(h.coordinator.pump());
    CHECK(h.coordinator.find(broken)->error->code == "failed");
}

TEST_CASE("slicing starts through Orca's own run and is read back, not waited on", "[tools][slicing]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    const auto& registry = ToolRegistry::instance();
    const auto plate = h.workspace.snapshot().plates.at(0).id;

    // Slicing replaces a computed result and nothing else.
    const auto& started = h.coordinator.submit({"slice_start", json{{"plateId", std::to_string(plate.value())}}.dump()}, "m-1");
    const std::string handle = started.action_id;
    h.pump_to_completion(handle);
    REQUIRE(h.coordinator.find(handle)->state == ToolState::Succeeded);
    const auto result = json::parse(h.coordinator.find(handle)->result_json);
    CHECK(registry.validate_output(*registry.find("slice_start"), result));
    CHECK(result["handle"] == handle);
    CHECK(result["started"] == true);
    CHECK(result["slicing"]["running"] == true);
    CHECK(result["slicing"]["plateId"] == std::to_string(plate.value()));
    CHECK(h.workspace.slice_starts == 1);

    // The call returned; the run has not finished. That is what the section is
    // for, and the handle says which run the reader is watching.
    const auto read = [&h](const char* correlation) {
        const std::string action = h.coordinator.submit({"workspace_inspect", R"({"sections":["slicing"]})"}, correlation).action_id;
        h.pump_to_completion(action);
        return json::parse(h.coordinator.find(action)->result_json)["slicing"];
    };
    auto during = read("m-2");
    CHECK(during["running"] == true);
    CHECK(during["handle"] == handle);
    CHECK(during["plates"][0]["sliced"] == false);

    // A second run while one is in flight is refused: nothing in Orca records
    // who started the first, so it may be the user's.
    const auto& refused = h.coordinator.submit({"slice_start", "{}"}, "m-3");
    h.pump_to_completion(refused.action_id);
    REQUIRE(h.coordinator.find(refused.action_id)->state == ToolState::Failed);
    CHECK(h.coordinator.find(refused.action_id)->error->code == "busy");
    CHECK(h.workspace.slice_starts == 1);

    // Taking over an existing slice is explicit in the call.
    const auto& preempting = h.coordinator.submit({"slice_start", R"({"preempt":true})"}, "m-4");
    CHECK(preempting.state == ToolState::Running);
    const std::string preempt_action = preempting.action_id;
    h.pump_to_completion(preempt_action);
    CHECK(h.coordinator.find(preempt_action)->state == ToolState::Succeeded);
    CHECK(h.workspace.slice_starts == 2);

    h.workspace.finish_slice_for_testing(true);
    auto after = read("m-5");
    CHECK(after["running"] == false);
    CHECK(after["plates"][0]["sliced"] == true);
    CHECK_FALSE(after.contains("plateId"));
}

TEST_CASE("the slice report says what the plate holds, or that it holds nothing", "[tools][slicing][report]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const auto plate = h.workspace.snapshot().plates.at(0).id;
    const auto read = [&h](const char* correlation, json arguments) {
        const std::string action = h.coordinator.submit({"slice_report", arguments.dump()}, correlation).action_id;
        h.pump_to_completion(action);
        return json::parse(h.coordinator.find(action)->result_json);
    };

    // Not sliced is an answer, not a failure -- and it carries no summary, so
    // nobody reads a print that takes no time and costs nothing.
    const auto empty = read("m-1", json::object());
    CHECK(registry.validate_output(*registry.find("slice_report"), empty));
    CHECK(empty["valid"] == false);
    CHECK_FALSE(empty.contains("summary"));

    Workspace::SliceReport report;
    report.print_time_seconds = 4500;
    report.total_grams        = 23.5;
    report.filaments          = {{0, 7800.0, 23.5, 0.47, true, 0.0, 0.0, 120.0}};
    report.has_cost           = true;
    report.total_cost         = 0.47;
    report.filament_changes   = 2;
    report.findings           = {{"", "Supports are enabled but nothing needs them", false, "cube-a"},
                                 {"1000C002", "The nozzle is too soft for this filament", true, ""},
                                 {"10018003", "Traditional timelapse may mark the surface", false, "", "timelapse"}};
    report.conflict           = "Conflicts of G-code paths at Z = 4.20mm (cube-a <-> cube-b)";
    report.print_blocked      = true;
    h.workspace.set_slice_report_for_testing(plate, report);
    h.workspace.set_plate_sliced(plate, true);

    const auto summary = read("m-2", json::object());
    CHECK(registry.validate_output(*registry.find("slice_report"), summary));
    CHECK(summary["valid"] == true);
    CHECK(summary["summary"]["printTimeSeconds"] == 4500);
    CHECK(summary["summary"]["filaments"][0]["lengthMm"] == 7800.0);
    CHECK(summary["summary"]["hasCost"] == true);
    // Summary is the default, so a caller checking a print does not pay for
    // findings it did not ask for.
    CHECK_FALSE(summary.contains("findings"));
    CHECK_FALSE(summary.contains("material"));

    const auto findings = read("m-3", json{{"sections", json::array({"findings", "material"})}});
    CHECK(registry.validate_output(*registry.find("slice_report"), findings));
    CHECK_FALSE(findings.contains("summary"));
    // Critical first: a bounded list must lose the mildest findings, never the
    // ones that stop the print.
    CHECK(findings["findings"]["items"][0]["code"] == "1000C002");
    CHECK(findings["findings"]["items"][0]["critical"] == true);
    CHECK(findings["findings"]["items"][1]["object"] == "cube-a");
    CHECK_FALSE(findings["findings"]["items"][1].contains("appliesWhen"));
    CHECK(findings["findings"]["items"][2]["appliesWhen"] == "timelapse");
    CHECK(findings["findings"]["conflict"] == report.conflict);
    CHECK(findings["findings"]["toolpathOutsideBed"] == false);
    CHECK(findings["findings"]["printBlocked"] == true);
    CHECK(findings["material"]["filamentChanges"] == 2);
    CHECK(findings["material"]["supportMm3"] == 120.0);

    // A slice being replaced is not a report: the numbers on screen are the
    // ones it is about to overwrite. An edit invalidates the slice first;
    // OrcaSlicer runs nothing for a plate that is sliced and unchanged.
    h.workspace.set_plate_sliced(plate, false);
    REQUIRE(h.workspace.start_slice(plate, false).succeeded());
    REQUIRE(h.workspace.snapshot().slicing.running);
    CHECK(read("m-4", json::object())["valid"] == false);
}

TEST_CASE("presets are listed by kind, filtered, and paged", "[tools][presets]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    h.workspace.set_presets_for_testing(Workspace::PresetKind::Filament,
                                        {{"Generic PLA @BBL", "Generic PLA", "BBL", true, true, true},
                                         {"Generic PETG @BBL", "Generic PETG", "BBL", true, false, true},
                                         {"My PLA tuned", "My PLA tuned", "", false, false, true},
                                         {"Generic ABS @Other", "Generic ABS", "Other", true, false, false}});
    const auto list = [&h](const char* correlation, json arguments) {
        const std::string action = h.coordinator.submit({"presets_list", arguments.dump()}, correlation).action_id;
        h.pump_to_completion(action);
        return json::parse(h.coordinator.find(action)->result_json);
    };

    // Compatible only by default: an incompatible preset is not something the
    // user can choose, so offering it would be a wrong answer.
    const auto compatible = list("m-1", json{{"kind", "filament"}});
    CHECK(registry.validate_output(*registry.find("presets_list"), compatible));
    CHECK(compatible["total"] == 3);
    CHECK(compatible["items"].size() == 3);
    CHECK(compatible["items"][0]["selected"] == true);
    CHECK(compatible["items"][0]["label"] == "Generic PLA");
    CHECK(compatible["items"][2]["system"] == false);
    CHECK(compatible["items"][2]["vendor"] == "");

    const auto everything = list("m-2", json{{"kind", "filament"}, {"compatibleOnly", false}});
    CHECK(everything["total"] == 4);
    CHECK(everything["items"][3]["compatible"] == false);

    const auto filtered = list("m-3", json{{"kind", "filament"}, {"query", "PETG"}});
    CHECK(filtered["total"] == 1);
    CHECK(filtered["items"][0]["name"] == "Generic PETG @BBL");

    // A page says how much it is a page of, so the agent knows to follow the
    // cursor rather than treating one page as the catalogue.
    const auto page = list("m-4", json{{"kind", "filament"}, {"limit", 2}});
    CHECK(page["items"].size() == 2);
    CHECK(page["total"] == 3);
    CHECK(page["truncated"] == true);
    const auto rest = list("m-5", json{{"kind", "filament"}, {"limit", 2}, {"cursor", page["nextCursor"]}});
    CHECK(rest["items"].size() == 1);
    CHECK(rest["truncated"] == false);
    CHECK(rest["items"][0]["name"] == "My PLA tuned");

    // A kind this fixture knows nothing about is an empty list, not a failure.
    const auto printers = list("m-6", json{{"kind", "printer"}});
    CHECK(printers["items"].empty());
    CHECK(printers["total"] == 0);

    CHECK_FALSE(registry.validate_call(*registry.find("presets_list"), R"({"kind":"sla"})").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("presets_list"), R"({"kind":"filament","limit":99})").valid());
}

TEST_CASE("printers are listed with what they reported and when", "[tools][printers]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    Workspace::PrinterDevice busy{"FAKE001", "Fake A1 mini", "N1", "lan", "printing"};
    busy.nozzle_diameter = 0.4;
    busy.materials       = {"Bambu PLA Basic"};
    busy.observed_at_ms  = 1789000000000;
    // A printer the app has heard nothing from is still a printer the user
    // has, and reports nothing rather than zeros.
    const Workspace::PrinterDevice silent{"OLD002", "Shelf printer", "X1", "cloud", "offline"};
    // A print host that answers without saying what its printer is doing.
    const Workspace::PrinterDevice host{"192.168.1.30", "192.168.1.30", "Flashforge AD5X", "", ""};
    h.workspace.set_printers_for_testing({busy, silent, host});

    const std::string action = h.coordinator.submit({"printer_list", "{}"}, "m-1").action_id;
    h.pump_to_completion(action);
    const auto result = json::parse(h.coordinator.find(action)->result_json);
    CHECK(registry.validate_output(*registry.find("printer_list"), result));
    REQUIRE(result["items"].size() == 3);
    CHECK_FALSE(result["items"][2].contains("activity"));
    CHECK(result["items"][0]["activity"] == "printing");
    CHECK(result["items"][0]["nozzleDiameter"] == 0.4);
    CHECK(result["items"][0]["materials"][0] == "Bambu PLA Basic");
    // A moment a person or a model can read, not an epoch count.
    CHECK(result["items"][0]["observedAt"] == "2026-09-10T00:26:40Z");
    CHECK(result["items"][1]["activity"] == "offline");
    CHECK_FALSE(result["items"][1].contains("nozzleDiameter"));
    CHECK_FALSE(result["items"][1].contains("observedAt"));
    CHECK(result["items"][1]["materials"].empty());
    CHECK(result["truncated"] == false);

    CHECK_FALSE(registry.validate_call(*registry.find("printer_list"), R"({"connected":true})").valid());
}

TEST_CASE("a print host's refused key, stopped Klipper and paused print are listed as such", "[tools][printers]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    const auto& registry = ToolRegistry::instance();
    const Workspace::PrinterDevice refused{"127.0.0.1:7131", "127.0.0.1:7131", "Generic Klipper Printer", "", "key_refused"};
    Workspace::PrinterDevice stopped{"127.0.0.1:7130", "127.0.0.1:7130", "Generic Klipper Printer", "", "klipper_stopped"};
    stopped.klipper_message = "Lost communication with MCU 'mcu'";
    Workspace::PrinterDevice paused{"127.0.0.1:7132", "127.0.0.1:7132", "Generic Klipper Printer", "", "paused"};
    paused.selected = true;
    h.workspace.set_printers_for_testing({refused, stopped, paused});

    const std::string action = h.coordinator.submit({"printer_list", "{}"}, "m-1").action_id;
    h.pump_to_completion(action);
    const auto result = json::parse(h.coordinator.find(action)->result_json);
    CHECK(registry.validate_output(*registry.find("printer_list"), result));
    REQUIRE(result["items"].size() == 3);
    CHECK(result["items"][0]["activity"] == "key_refused");
    CHECK_FALSE(result["items"][0].contains("klipperMessage"));
    CHECK(result["items"][1]["activity"] == "klipper_stopped");
    // Klipper's own words, not a sentence of the app's.
    CHECK(result["items"][1]["klipperMessage"] == "Lost communication with MCU 'mcu'");
    CHECK(result["items"][2]["activity"] == "paused");

    // The printer section says the same of the selected printer.
    const std::string id = h.coordinator.submit({"workspace_inspect", R"({"sections":["printer"]})"}, "m-2").action_id;
    h.pump_to_completion(id);
    REQUIRE(h.coordinator.find(id)->state == ToolState::Succeeded);
    const auto inspected = json::parse(h.coordinator.find(id)->result_json);
    CHECK(registry.validate_output(*registry.find("workspace_inspect"), inspected));
    CHECK(inspected["printer"]["observed"]["activity"] == "paused");
}

TEST_CASE("the printer section sets what is configured beside what the machine says", "[tools][printer]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    const auto& registry = ToolRegistry::instance();
    auto inspect = [&h, &registry]() {
        const std::string id = h.coordinator.submit({"workspace_inspect", R"({"sections":["printer"]})"}, "m-1").action_id;
        h.coordinator.pump();
        REQUIRE(h.coordinator.find(id)->state == ToolState::Succeeded);
        const auto result = json::parse(h.coordinator.find(id)->result_json);
        CHECK(registry.validate_output(*registry.find("workspace_inspect"), result));
        return result["printer"];
    };

    Workspace::ConfiguredPrinter configured;
    configured.preset           = "Bambu Lab A1 mini 0.2 nozzle";
    configured.model            = "N1";
    configured.nozzle_diameters = {0.2};
    configured.plate_type       = "Textured PEI Plate";
    configured.filaments        = {{"Bambu PETG HF", "PETG"}};
    h.workspace.set_configured_printer_for_testing(configured);

    // Nothing connected: the configured side alone, facts filed under the preset.
    auto printer = inspect();
    CHECK(printer["configured"]["plateType"] == "Textured PEI Plate");
    CHECK_FALSE(printer.contains("observed"));
    CHECK(printer["factKey"] == "preset:Bambu Lab A1 mini 0.2 nozzle");
    CHECK(printer["mismatches"].empty());
    CHECK(printer["plateObservable"] == false);

    Workspace::PrinterDevice other;
    other.id = "B2"; other.name = "Garage"; other.model = "N1"; other.activity = "idle";
    Workspace::PrinterDevice device;
    device.id = "FAKE001"; device.name = "Desk"; device.model = "N1"; device.activity = "printing";
    device.selected = true; device.nozzle_diameter = 0.4; device.progress_percent = 42; device.job = "benchy";
    device.bed_temperature = 60.; device.materials = {"Bambu PLA Basic"}; device.material_types = {"PLA"};
    h.workspace.set_printers_for_testing({other, device});
    store.confirm_printer_facts("device:FAKE001", {{"plate", "Smooth PEI Plate"}});

    printer = inspect();
    CHECK(printer["observed"]["id"] == "FAKE001");
    CHECK(printer["observed"]["progressPercent"] == 42);
    CHECK(printer["observed"]["job"] == "benchy");
    CHECK(printer["factKey"] == "device:FAKE001");
    REQUIRE(printer["confirmedFacts"].size() == 1);
    CHECK(printer["confirmedFacts"][0]["value"] == "Smooth PEI Plate");
    const auto& mismatches = printer["mismatches"];
    REQUIRE(mismatches.size() == 3);
    CHECK(mismatches[0] == json{{"what", "plate"}, {"configured", "Textured PEI Plate"}, {"observed", "Smooth PEI Plate"}, {"source", "user_confirmed"}});
    CHECK(mismatches[1] == json{{"what", "nozzle"}, {"configured", "0.2"}, {"observed", "0.4"}, {"source", "device"}});
    CHECK(mismatches[2] == json{{"what", "filament"}, {"configured", "PETG"}, {"observed", "PLA"}, {"source", "device"}});

    // The sizes the model reads say "0.2", not "0,2", in a language that writes 0,2.
    {
        CommaLocale comma;
        if (comma.active())
            CHECK(inspect()["mismatches"][1] == mismatches[1]);
    }

    // What agrees is not a mismatch, whatever the case.
    configured.nozzle_diameters = {0.4};
    configured.filaments        = {{"Generic PLA", "pla"}};
    configured.plate_type       = "smooth pei plate";
    h.workspace.set_configured_printer_for_testing(configured);
    CHECK(inspect()["mismatches"].empty());
}

TEST_CASE("a model the printer did not report is never a mismatch", "[tools][printer]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    auto inspect = [&h]() {
        const std::string id = h.coordinator.submit({"workspace_inspect", R"({"sections":["printer"]})"}, "m-1").action_id;
        h.coordinator.pump();
        REQUIRE(h.coordinator.find(id)->state == ToolState::Succeeded);
        return json::parse(h.coordinator.find(id)->result_json)["printer"];
    };

    Workspace::ConfiguredPrinter configured;
    configured.preset = "Creality K2 Pro 0.4 nozzle";
    configured.model  = "Creality_K2_Pro";
    h.workspace.set_configured_printer_for_testing(configured);

    // A print host's device entry carries the model of the preset that was
    // selected when the app made it, here one a file had switched to.
    Workspace::PrinterDevice device;
    device.id = "192.168.1.20"; device.model = "Creality Hi"; device.selected = true;
    h.workspace.set_printers_for_testing({device});
    CHECK(inspect()["mismatches"].empty());

    // A Bambu Lab printer says what it is.
    device.model_reported = true;
    h.workspace.set_printers_for_testing({device});
    const auto mismatches = inspect()["mismatches"];
    REQUIRE(mismatches.size() == 1);
    CHECK(mismatches[0] == json{{"what", "model"}, {"configured", "Creality_K2_Pro"}, {"observed", "Creality Hi"}, {"source", "device"}});
}

TEST_CASE("a printer setup is previewed, applied, and read back", "[tools][printer][setup]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    const auto& registry = ToolRegistry::instance();
    Workspace::ConfiguredPrinter configured;
    configured.preset           = "A1 mini 0.4";
    configured.model            = "N1";
    configured.nozzle_diameters = {0.4};
    configured.plate_type       = "Textured PEI Plate";
    configured.filaments        = {{"Generic PLA", "PLA"}};
    h.workspace.set_configured_printer_for_testing(configured);
    h.workspace.set_setup_for_testing("0.20mm Standard", {"Textured PEI Plate", "Cool Plate"},
                                      {{"Generic PLA", "PLA"}, {"Generic PETG", "PETG"}});
    h.workspace.set_presets_for_testing(Workspace::PresetKind::Printer, {{"A1 mini 0.4"}, {"A1 mini 0.2"}});
    h.workspace.set_presets_for_testing(Workspace::PresetKind::Filament, {{"Generic PLA"}, {"Generic PETG"}});
    Workspace::PresetEntry wrong{"0.08mm Fine"};
    wrong.compatible = false;
    h.workspace.set_presets_for_testing(Workspace::PresetKind::Process, {{"0.20mm Standard"}, wrong});
    Workspace::PrinterDevice device;
    device.id = "FAKE001"; device.model = "N1"; device.selected = true; device.nozzle_diameter = 0.4;
    device.material_types = {"PLA"};
    h.workspace.set_printers_for_testing({device});
    h.workspace.m_printer_nozzles["A1 mini 0.2"] = {0.2};

    auto run = [&h](const char* tool, const json& arguments) {
        const std::string id = h.coordinator.submit({tool, arguments.dump()}, "m-1").action_id;
        h.pump_to_completion(id);
        return *h.coordinator.find(id);
    };

    // The preview changes nothing, and says what would still disagree.
    const auto revision = h.workspace.snapshot().revision;
    const auto previewed = run("printer_setup_preview", json{{"printerPreset", "A1 mini 0.2"}, {"filamentPresets", {"Generic PETG"}}});
    REQUIRE(previewed.state == ToolState::Succeeded);
    const auto preview = json::parse(previewed.result_json);
    CHECK(registry.validate_output(*registry.find("printer_setup_preview"), preview));
    CHECK(preview["valid"] == true);
    CHECK(preview["resulting"]["filamentPresets"] == json::array({"Generic PETG"}));
    // The connected printer reports a 0.4 mm nozzle and PLA loaded.
    REQUIRE(preview["mismatches"].size() == 2);
    CHECK(preview["mismatches"][0]["what"] == "nozzle");
    CHECK(preview["mismatches"][1]["what"] == "filament");
    // It names what the user would have to change at the printer.
    CHECK(preview["needsUserConfirmation"] ==
          json::array({{{"kind", "nozzle"}, {"from", "0.4 mm"}, {"to", "0.2 mm"}},
                       {{"kind", "filament"}, {"slot", 1}, {"from", "Generic PLA"}, {"to", "Generic PETG"}}}));
    CHECK(h.workspace.snapshot().revision == revision);
    CHECK(h.workspace.setup_applies == 0);

    const auto invalid = run("printer_setup_preview", json{{"processPreset", "0.08mm Fine"}, {"plateType", "Glass"}});
    const auto refused = json::parse(invalid.result_json);
    CHECK(refused["valid"] == false);
    CHECK(refused["issues"].size() == 2);
    CHECK(run("printer_setup", json{{"plateType", "Glass"}}).error->code == "unsupported_plate");

    // A nozzle and a plate to change at the printer need the user's yes;
    // without it nothing applies and the refusal names both.
    h.workspace.m_process_dirty = true;
    h.workspace.m_process_incompatible_after_printer = true;
    json setup{{"printerPreset", "A1 mini 0.2"}, {"plateType", "Cool Plate"},
               {"confirmFacts", {{{"fact", "plate"}, {"value", "Cool Plate"}, {"hours", 8}}}}};
    const ToolActivity unconfirmed = h.coordinator.submit({"printer_setup", setup.dump()}, "m-2");
    REQUIRE(unconfirmed.state == ToolState::Failed);
    CHECK(unconfirmed.error->code == "needs_step");
    CHECK(unconfirmed.error->message ==
          "These changes need the user's explicit confirmation, because each needs them to do something at the printer: "
          "nozzle, 0.4 mm to 0.2 mm; plate, Textured PEI Plate to Cool Plate. Ask the user, then make the change with "
          "userConfirmed true. A change the user asked for in their own words is confirmed.");
    CHECK(json::parse(unconfirmed.error->details_json)["needsUserConfirmation"].size() == 2);
    CHECK(h.workspace.setup_applies == 0);
    setup["userConfirmed"] = false;
    CHECK(h.coordinator.submit({"printer_setup", setup.dump()}, "m-2").error->code == "needs_step");

    // Unsaved edits are dropped without asking, and the result lists them.
    setup["userConfirmed"] = true;
    const ToolActivity card = h.coordinator.submit({"printer_setup", setup.dump()}, "m-2");
    REQUIRE(card.state == ToolState::Running);
    CHECK(card.title == "Set up A1 mini 0.2, Cool Plate; replaces process 0.20mm Standard; "
                        "discards 2 unsaved edits in 0.20mm Standard; plate: Cool Plate");
    CHECK(h.workspace.setup_applies == 0);
    h.pump_to_completion(card.action_id);
    const ToolActivity done = *h.coordinator.find(card.action_id);
    REQUIRE(done.state == ToolState::Succeeded);
    const auto result = json::parse(done.result_json);
    CHECK(registry.validate_output(*registry.find("printer_setup"), result));
    CHECK(result["printer"]["configured"]["preset"] == "A1 mini 0.2");
    CHECK(result["processPreset"] == "substitute process");
    CHECK(result["substituted"][0]["kind"] == "process");
    CHECK(result["discarded"][0]["count"] == 2);
    REQUIRE(result["printer"]["confirmedFacts"].size() == 1);
    // The connected printer still reports its 0.4 mm nozzle.
    REQUIRE(result["printer"]["mismatches"].size() == 1);
    CHECK(result["printer"]["mismatches"][0]["what"] == "nozzle");
    CHECK(h.workspace.setup_applies == 1);

    // A setup submitted against presets that have since changed does not apply.
    const ToolActivity stale = h.coordinator.submit({"printer_setup", json{{"printerPreset", "A1 mini 0.4"}}.dump()}, "m-3");
    REQUIRE(stale.state == ToolState::Running);
    h.workspace.set_setup_for_testing("0.20mm Standard", {"Textured PEI Plate"}, {});
    h.workspace.m_process_incompatible_after_printer = false;
    h.workspace.m_process_dirty = false;
    h.pump_to_completion(stale.action_id);
    CHECK(h.coordinator.find(stale.action_id)->error->code == "stale_workspace");
    // It names what changed, and nothing that did not.
    CHECK_THAT(h.coordinator.find(stale.action_id)->error->message,
               Catch::Matchers::ContainsSubstring("process was ") && Catch::Matchers::ContainsSubstring("is now \"0.20mm Standard\"") &&
                   !Catch::Matchers::ContainsSubstring("printer was"));
    CHECK(h.workspace.setup_applies == 1);

    // Facts alone need no preset change.
    const auto facts = run("printer_setup", json{{"confirmFacts", {{{"fact", "bed_clear"}, {"value", "yes"}}}}});
    REQUIRE(facts.state == ToolState::Succeeded);
    CHECK(facts.title == "Record printer facts; bed_clear: yes");
    CHECK(json::parse(facts.result_json)["printer"]["confirmedFacts"].size() == 2);

    // A filament the app ships that is not in the person's list yet is
    // listed after theirs, and choosing it adds it there; the model is told.
    Workspace::PresetEntry shipped{"Generic ASA", "Generic ASA", "Generic", true};
    shipped.set_up = false;
    h.workspace.set_presets_for_testing(Workspace::PresetKind::Filament, {{"Generic PLA"}, {"Generic PETG"}, shipped});
    const auto listed = run("presets_list", json{{"kind", "filament"}});
    CHECK(registry.validate_output(*registry.find("presets_list"), json::parse(listed.result_json)));
    CHECK(json::parse(listed.result_json)["items"][2]["setUp"] == false);
    CHECK(json::parse(listed.result_json)["items"][0]["setUp"] == true);
    const auto adds = json::parse(run("printer_setup_preview", json{{"filamentPresets", {"Generic ASA"}}}).result_json);
    CHECK(registry.validate_output(*registry.find("printer_setup_preview"), adds));
    CHECK(adds["addedFilaments"] == json::array({"Generic ASA"}));
    CHECK(run("printer_setup", json{{"filamentPresets", {"Generic ASA"}}}).error->code == "needs_step");
    const auto added = run("printer_setup", json{{"filamentPresets", {"Generic ASA"}}, {"userConfirmed", true}});
    REQUIRE(added.state == ToolState::Succeeded);
    CHECK(registry.validate_output(*registry.find("printer_setup"), json::parse(added.result_json)));
    CHECK(json::parse(added.result_json)["addedFilaments"] == json::array({"Generic ASA"}));
    // Once in the list, choosing it again adds nothing.
    CHECK(json::parse(run("printer_setup_preview", json{{"filamentPresets", {"Generic ASA"}}}).result_json)["addedFilaments"].empty());

    // More filaments than slots add slots; each added slot, and a colour
    // changed on a slot it keeps, is a spool to load at the printer.
    const auto more = run("printer_setup_preview", json{{"filamentPresets", {"Generic PLA", "Generic PETG"}},
                                                        {"filamentColours", {"#FFFFFF", "#FF0000"}}});
    const auto more_preview = json::parse(more.result_json);
    CHECK(registry.validate_output(*registry.find("printer_setup_preview"), more_preview));
    CHECK(more_preview["valid"] == true);
    CHECK(more_preview["addedSlots"] == 1);
    CHECK(more_preview["resulting"]["filamentPresets"] == json::array({"Generic PLA", "Generic PETG"}));
    CHECK(more_preview["resulting"]["filamentColours"] == json::array({"#FFFFFF", "#FF0000"}));
    CHECK(more_preview["needsUserConfirmation"] ==
          json::array({{{"kind", "filament"}, {"slot", 1}, {"from", "Generic ASA"}, {"to", "Generic PLA #FFFFFF"}},
                       {{"kind", "filament"}, {"slot", 2}, {"from", ""}, {"to", "Generic PETG #FF0000"}}}));
    const auto two = run("printer_setup", json{{"filamentPresets", {"Generic PLA", "Generic PETG"}},
                                               {"filamentColours", {"#FFFFFF", "#FF0000"}}, {"userConfirmed", true}});
    REQUIRE(two.state == ToolState::Succeeded);
    const auto two_result = json::parse(two.result_json);
    CHECK(registry.validate_output(*registry.find("printer_setup"), two_result));
    REQUIRE(two_result["printer"]["configured"]["filaments"].size() == 2);
    CHECK(two_result["printer"]["configured"]["filaments"][1]["colour"] == "#FF0000");
    // The same colour again is no change at the printer.
    CHECK(json::parse(run("printer_setup_preview", json{{"filamentColours", {"#ffffff"}}}).result_json)["needsUserConfirmation"].empty());

    CHECK(registry.validate_call(*registry.find("printer_setup_preview"), R"({"filamentColours":["","#a0B1c2"]})").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("printer_setup_preview"), R"({"filamentColours":["red"]})").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("printer_setup_preview"), R"({"filamentColours":["#FFF"]})").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("printer_setup_preview"), R"({"filamentColours":[]})").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("printer_setup"), "{}").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("printer_setup"), R"({"printerPreset":"x","unsavedEdits":"discard"})").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("printer_setup"), R"({"confirmFacts":[{"fact":"plate","value":"x","hours":0}]})").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("printer_setup"), R"({"plateType":"x","userConfirmed":"yes"})").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("printer_setup_preview"), R"({"plateType":"x","userConfirmed":true})").valid());
}

TEST_CASE("opening a project names the activity and reports what was asked", "[tools][project]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    const auto& registry = ToolRegistry::instance();
    const std::filesystem::path folder = std::filesystem::temp_directory_path() /
        ("jusprin-open-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(folder);
    const std::string model = (folder / "bracket.stl").u8string();
    std::ofstream(folder / "bracket.stl") << "solid bracket\nendsolid bracket\n";
    auto submit = [&h](const json& arguments) {
        return ToolActivity(h.coordinator.submit({"project_open", arguments.dump()}, "m-1"));
    };

    CHECK(submit(json{{"path", (folder / "missing.stl").u8string()}}).error->code == "invalid_arguments");
    CHECK(submit(json{{"path", "bracket.stl"}}).error->code == "invalid_arguments");
    // Each says which of the three the path is.
    const std::string missing = (folder / "missing.stl").u8string();
    CHECK(submit(json{{"path", missing}}).error->message == "There is no file " + missing + ".");
    CHECK(submit(json{{"path", "bracket.stl"}}).error->message == "bracket.stl is not a full path. Give the absolute path of the file.");
    CHECK(submit(json{{"path", folder.u8string()}}).error->message == folder.u8string() + " is a folder, not a file.");

    // A project with unsaved changes is replaced without asking.
    auto setup = h.workspace.snapshot().setup;
    setup.project_dirty = true;
    setup.project_name  = "Backpack";
    h.workspace.set_setup(setup);

    h.workspace.m_load_messages = {{"JusPrin - Object too small", "The object from file bracket.stl is too small.",
                                    {"yes", "no"}, "no", true}};
    const ToolActivity opening = submit(json{{"path", model}, {"unitConversion", "inches"}});
    CHECK(opening.title == "Open " + model);
    for (int tick = 0; tick < 10 && h.coordinator.find(opening.action_id) != nullptr; ++tick)
        h.coordinator.pump();
    // The open's record leaves with the project it closed; its last event
    // carries the result.
    const auto last = std::find_if(h.events.rbegin(), h.events.rend(),
                                   [&](const ToolActivity& event) { return event.action_id == opening.action_id; });
    REQUIRE(last != h.events.rend());
    const ToolActivity done = *last;
    REQUIRE(done.state == ToolState::Succeeded);
    const auto result = json::parse(done.result_json);
    CHECK(registry.validate_output(*registry.find("project_open"), result));
    CHECK(result["projectName"] == "bracket");
    CHECK(result["objectCount"] == 1);
    // What Orca said reaches the Agent as Orca worded it, with the answer
    // that changed least.
    const json& messages = result["report"]["messages"]["items"];
    REQUIRE(messages.size() == 1);
    CHECK(messages[0]["title"] == "JusPrin - Object too small");
    CHECK(messages[0]["answer"] == "no");
    CHECK(messages[0]["buttons"] == json::array({"yes", "no"}));
    CHECK_FALSE(messages[0].contains("recognized"));
    CHECK(result["report"]["startedBy"] == "agent");
    CHECK(result["report"]["projectOpened"] == true);
    CHECK(result["sessionId"] != std::to_string(opening.session));
    CHECK(h.workspace.last_open.units == Workspace::UnitChoice::Inches);

    const ToolActivity fresh = submit(json{{"new", true}});
    REQUIRE(fresh.state == ToolState::Running);
    CHECK(fresh.title == "Start a new project");

    // A file opened before: whether to continue its project is the person's
    // to say, through the caller; each answer does what it says.
    std::vector<std::string> continued, recorded;
    h.coordinator.set_earlier_projects(
        [&](const std::string& path) -> std::optional<ToolExecutionCoordinator::EarlierProject> {
            if (path != model) return std::nullopt;
            return ToolExecutionCoordinator::EarlierProject{"p-1", "Bracket", false, true};
        },
        [&](const std::string& id) { continued.push_back(id); return std::string(); },
        [&](const std::string& path) { recorded.push_back(path); });
    const ToolActivity asked = submit(json{{"path", model}});
    REQUIRE(asked.error.has_value());
    CHECK(asked.error->code == "opened_before");
    CHECK(json::parse(asked.error->details_json) == json{{"project", "Bracket"}, {"current", false}, {"fileChanged", true}});
    const auto settle = [&h](const ToolActivity& activity) {
        for (int tick = 0; tick < 10 && h.coordinator.find(activity.action_id) != nullptr; ++tick) h.coordinator.pump();
    };
    settle(fresh);
    const int opens = h.workspace.opens;
    const ToolActivity existing = submit(json{{"path", model}, {"openedBefore", "existing"}});
    CHECK(existing.title == "Continue Bracket");
    settle(existing);
    CHECK(continued == std::vector<std::string>{"p-1"});
    CHECK(h.workspace.opens == opens);
    // What opening it failed with is what the call says.
    std::string open_problem = "the version store is damaged";
    h.coordinator.set_earlier_projects(
        [&](const std::string& path) -> std::optional<ToolExecutionCoordinator::EarlierProject> {
            if (path != model) return std::nullopt;
            return ToolExecutionCoordinator::EarlierProject{"p-1", "Bracket", false, true};
        },
        [&](const std::string&) { return open_problem; },
        [&](const std::string& path) { recorded.push_back(path); });
    const ToolActivity not_opened = submit(json{{"path", model}, {"openedBefore", "existing"}});
    settle(not_opened);
    const auto not_opened_end = std::find_if(h.events.rbegin(), h.events.rend(), [&](const ToolActivity& event) {
        return event.action_id == not_opened.action_id && tool_state_terminal(event.state);
    });
    REQUIRE(not_opened_end != h.events.rend());
    REQUIRE(not_opened_end->error.has_value());
    CHECK(not_opened_end->error->message == "The saved project could not be opened: the version store is damaged");
    open_problem.clear();
    settle(submit(json{{"path", model}, {"openedBefore", "new"}}));
    CHECK(h.workspace.opens == opens + 1);
    CHECK(recorded == std::vector<std::string>{model});
    CHECK_FALSE(registry.validate_call(*registry.find("project_open"), R"({"new":true,"openedBefore":"new"})").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("project_open"), json{{"path", model}, {"openedBefore", "keep"}}.dump()).valid());

    // Saved projects that cannot be read leave the question unanswerable:
    // nothing opens, at the request or at its run, and the call says why,
    // with the file system's reason.
    h.coordinator.set_earlier_projects(
        [](const std::string&) -> std::optional<ToolExecutionCoordinator::EarlierProject> {
            throw Slic3r::GUI::JusPrin::Workspace::ProjectsUnreadable("projects: Permission denied");
        },
        [&](const std::string& id) { continued.push_back(id); return std::string(); }, {});
    const int opens_before_unreadable = h.workspace.opens;
    const ToolActivity unreadable = submit(json{{"path", model}});
    REQUIRE(unreadable.error.has_value());
    CHECK(unreadable.error->code == "local_save_failed");
    CHECK(unreadable.error->message.find("could not read its saved projects") != std::string::npos);
    CHECK(unreadable.error->message.find("projects: Permission denied") != std::string::npos);
    const ToolActivity unreadable_existing = submit(json{{"path", model}, {"openedBefore", "existing"}});
    settle(unreadable_existing);
    const auto unreadable_end = std::find_if(h.events.rbegin(), h.events.rend(), [&](const ToolActivity& event) {
        return event.action_id == unreadable_existing.action_id && tool_state_terminal(event.state);
    });
    REQUIRE(unreadable_end != h.events.rend());
    REQUIRE(unreadable_end->error.has_value());
    CHECK(unreadable_end->error->message.find("projects: Permission denied") != std::string::npos);
    CHECK(h.workspace.opens == opens_before_unreadable);
    CHECK(continued == std::vector<std::string>{"p-1"});
    h.coordinator.set_earlier_projects({}, {}, {});

    const auto& definition = *registry.find("project_open");
    CHECK_FALSE(registry.validate_call(definition, "{}").valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"path", model}, {"new", true}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, R"({"new":false})").valid());
    CHECK_FALSE(registry.validate_call(definition, R"({"new":true,"unitConversion":"inches"})").valid());
    // The dialog answers are no longer inputs: OrcaSlicer asks nothing.
    CHECK_FALSE(registry.validate_call(definition, json{{"path", model}, {"oversized", "scaleToFit"}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"path", model}, {"unitConversion", "convertIfTiny"}}.dump()).valid());
    CHECK(submit(json{{"path", (folder / "x.3mf").u8string()}}).error->code == "invalid_arguments");
    std::ofstream(folder / "x.3mf") << "x";
    CHECK(submit(json{{"path", (folder / "x.3mf").u8string()}, {"unitConversion", "inches"}}).error->code == "invalid_arguments");
    std::filesystem::remove_all(folder);
}

TEST_CASE("a calibration test is made in a calibration project, opening one from any other", "[tools][calibration]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    const auto& registry   = ToolRegistry::instance();
    const auto& definition = *registry.find("calibration_generate");
    CHECK(definition.action_class == ActionClass::Mutation);
    CHECK(definition.exposure == (ToolExposure::InApp | ToolExposure::Mcp));
    // The host's side of a calibration project, recorded.
    bool                              in_calibration_project = false;
    std::vector<CalibrationHandover>  opened;
    int                               continued = 0;
    std::vector<std::pair<bool, bool>> finished; // made, by the in-app Agent
    h.coordinator.set_calibration_project(
        {[&] { return in_calibration_project; },
         [&](const CalibrationHandover& handover, bool) { opened.push_back(handover); in_calibration_project = true; },
         [&](const std::function<void()>& generate) { ++continued; generate(); },
         [&](bool made, bool by_agent) { finished.emplace_back(made, by_agent); }});
    const auto submit = [&h](const json& arguments, ToolSource source = ToolSource::Agent) {
        return ToolActivity(h.coordinator.submit({"calibration_generate", arguments.dump()}, "m-1", ToolExecutionPacing{}, source));
    };
    const auto settle = [&h](const ToolActivity& activity) {
        for (int tick = 0; tick < 10 && h.coordinator.find(activity.action_id) != nullptr; ++tick) h.coordinator.pump();
        const auto last = std::find_if(h.events.rbegin(), h.events.rend(),
                                       [&](const ToolActivity& event) { return event.action_id == activity.action_id; });
        REQUIRE(last != h.events.rend());
        return *last;
    };

    // Each test takes its own dialog's parameters and no other's; the
    // calibration project is named by the app, not the call.
    CHECK_FALSE(registry.validate_call(definition, R"({"test":"temperature","start":230})").valid());
    CHECK_FALSE(registry.validate_call(definition, R"({"test":"temperature","start":230,"end":200,"step":5})").valid());
    CHECK_FALSE(registry.validate_call(definition, R"({"test":"flow","start":0.9})").valid());
    CHECK_FALSE(registry.validate_call(definition, R"({"test":"flow","pass":3})").valid());
    CHECK_FALSE(registry.validate_call(definition, R"({"test":"pressure_advance","linear":true})").valid());
    CHECK_FALSE(registry.validate_call(definition, R"({"test":"pressure_advance","method":"spiral"})").valid());
    CHECK_FALSE(registry.validate_call(definition, R"({"test":"retraction"})").valid());
    CHECK_FALSE(registry.validate_call(definition, R"({"test":"flow","projectName":"PETG tower"})").valid());
    CHECK_FALSE(registry.validate_call(definition, R"({"test":"flow","symptom":5})").valid());
    CHECK(registry.validate_call(definition, R"({"test":"pressure_advance"})").valid());
    CHECK(registry.validate_call(definition, R"({"test":"flow","pass":2,"linear":false,"symptom":"gaps on top"})").valid());

    // A range Orca's dialog refuses closes nothing.
    const std::uint64_t session = h.workspace.snapshot().session.value();
    for (const json& refused : {json{{"test", "temperature"}, {"start", 200}, {"end", 230}},
                                json{{"test", "temperature"}, {"start", 232}, {"end", 212}},
                                json{{"test", "temperature"}, {"start", 600}, {"end", 230}},
                                json{{"test", "pressure_advance"}, {"start", 0.1}, {"end", 0.05}},
                                json{{"test", "pressure_advance"}, {"step", 0.0001}}}) {
        const ToolActivity activity = submit(refused);
        REQUIRE(activity.error.has_value());
        CHECK(activity.error->code == "invalid_arguments");
    }
    CHECK(h.workspace.calibrations == 0);
    CHECK(h.workspace.snapshot().session.value() == session);

    // From the person's own project (the symptom path): it is released as an
    // open releases it, the calibration project for its filament and printer
    // opens with the symptom handed over, and the test is made in it. The
    // call stays with the project it closed.
    Workspace::WorkspaceSetup setup = h.workspace.snapshot().setup;
    setup.filament_preset = "Fixture PLA";
    setup.printer_preset  = "Fixture printer";
    h.workspace.set_setup(setup);
    const std::string started_from = h.workspace.snapshot().setup.project_name;
    const ToolActivity tower = submit(json{{"test", "temperature"}, {"start", 250}, {"end", 230}, {"symptom", "hairs between the posts"}});
    CHECK(tower.title == "Make a temperature tower, 250 °C to 230 °C");
    const ToolActivity done = settle(tower);
    REQUIRE(done.state == ToolState::Succeeded);
    CHECK(h.workspace.opens == 1);
    CHECK(h.workspace.last_open.new_project);
    CHECK(h.workspace.last_open.name == "Calibration · Fixture PLA · Fixture printer");
    REQUIRE(opened.size() == 1);
    CHECK(opened[0].started_from == started_from);
    CHECK(opened[0].filament == "Fixture PLA");
    CHECK(opened[0].printer == "Fixture printer");
    CHECK(opened[0].symptom == "hairs between the posts");
    CHECK(continued == 1);
    CHECK(done.session == session);
    const json result = json::parse(done.result_json);
    CHECK(registry.validate_output(definition, result));
    CHECK(result["projectName"] == "Calibration · Fixture PLA · Fixture printer");
    CHECK(result["applied"] == json{{"start", 250.}, {"end", 230.}, {"step", 5.}});
    CHECK(result["sessionId"] != std::to_string(session));
    CHECK(result["objects"].size() == 1);
    CHECK(result["summary"] == "The temperature tower is ready in this project, \"Calibration · Fixture PLA · Fixture printer\": "
                               "blocks from 250 °C at the bottom to 230 °C at the top, 5 °C apart. Its changes to the "
                               "presets are for this test only and are not saved.");
    CHECK(finished == std::vector<std::pair<bool, bool>>{{true, true}});

    // In a calibration project the test is made in it and the project goes
    // on: nothing is opened, and the call takes the session it made, so its
    // result belongs to the chat that asked.
    const json pattern_done = json::parse(settle(submit(json{{"test", "pressure_advance"}, {"method", "pattern"},
                                                             {"extruderType", "bowden"}})).result_json);
    CHECK(pattern_done["applied"] == json{{"start", 0.}, {"end", 1.}, {"step", 0.05}, {"method", "pattern"}, {"extruderType", "bowden"}});
    CHECK(h.workspace.last_calibration.method == Workspace::PressureAdvanceMethod::Pattern);
    CHECK(h.workspace.opens == 1);
    CHECK(opened.size() == 1);
    CHECK(continued == 2);
    const ToolActivity flow = settle(submit(json{{"test", "flow"}}));
    CHECK(flow.session == h.workspace.snapshot().session.value());
    const json flow_result = json::parse(flow.result_json);
    CHECK(flow_result["applied"] == json{{"pass", 1}, {"linear", true}});
    CHECK(flow_result["objects"].size() == 2);
    CHECK(flow_result["projectName"] == "Calibration · Fixture PLA · Fixture printer");

    // An external client's call is told apart, for the host not to speak.
    const ToolActivity external = settle(submit(json{{"test", "flow"}}, ToolSource::Mcp));
    CHECK(external.state == ToolState::Succeeded);
    CHECK(finished.back() == std::pair<bool, bool>{true, false});

    // A generator that makes nothing fails the call, and the host is told.
    h.workspace.calibration_release_fails = true;
    const ToolActivity failed = settle(submit(json{{"test", "flow"}}));
    REQUIRE(failed.error.has_value());
    CHECK(failed.error->code == "failed");
    CHECK(finished.back() == std::pair<bool, bool>{false, true});
}

TEST_CASE("the project section reports the file's own words with their source", "[tools][project]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    h.workspace.set_project_path_for_testing("C:/prints/bracket.3mf", true);
    h.workspace.m_details.designer    = "Ada";
    h.workspace.m_details.license     = "CC-BY-NC-4.0";
    h.workspace.m_details.attachments = {{"Model Pictures/front.png", "Model Pictures", 2048}};
    h.workspace.m_details.backup_current = false;
    const std::string id = h.coordinator.submit({"workspace_inspect", R"({"sections":["project"]})"}, "m-1").action_id;
    h.coordinator.pump();
    REQUIRE(h.coordinator.find(id)->state == ToolState::Succeeded);
    const auto result = json::parse(h.coordinator.find(id)->result_json);
    CHECK(registry.validate_output(*registry.find("workspace_inspect"), result));
    const auto& project = result["project"];
    CHECK(project["path"] == "C:/prints/bracket.3mf");
    CHECK(project["dirty"] == true);
    CHECK(project["details"]["license"] == json{{"value", "CC-BY-NC-4.0"}, {"provenance", "project_file"}});
    CHECK_FALSE(project["details"].contains("description"));
    CHECK(project["attachments"]["items"][0]["attachmentId"] == "Model Pictures/front.png");
    CHECK(project["backupCurrent"] == false);
    CHECK_FALSE(result.contains("plates"));
}

TEST_CASE("object analysis reports geometry, and a measure fails once its handles expire", "[tools][geometry]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const std::string session = std::to_string(h.workspace.snapshot().session.value());
    const std::string cube    = std::to_string(h.cube_id().value());
    Workspace::ObjectAnalysis analysis;
    Workspace::MeshFacts mesh;
    mesh.size = {20, 20, 20};
    mesh.volume = 8000;
    mesh.facets = 12;
    mesh.parts = 1;
    mesh.units_suspicion = "inches";
    analysis.mesh = mesh;
    Workspace::ObjectFeatures features;
    features.faces = {{"f1-21-0-0-0", 400, {0, 0, -1}, {10, 10, 0}, {20, 20}}};
    features.holes = {{"f1-21-0-1-0", 5.2, {10, 10, 20}, {0, 0, 1}}};
    analysis.features = features;
    Workspace::ObjectFit fit;
    fit.instances = {{0, h.workspace.snapshot().plates[0].id, true}};
    analysis.fit = fit;
    Workspace::FeatureMeasurement measurement;
    measurement.distance = 20;
    measurement.angle = 180;
    analysis.measurement = measurement;
    h.workspace.set_analysis_for_testing(h.cube_id(), analysis);

    auto run = [&h](const json& arguments) {
        const std::string id = h.coordinator.submit({"object_analyze", arguments.dump()}, "m-1").action_id;
        h.coordinator.pump();
        return *h.coordinator.find(id);
    };
    const auto read = run(json{{"sessionId", session}, {"objectId", cube}, {"include", {"mesh", "features", "fit"}}});
    REQUIRE(read.state == ToolState::Succeeded);
    const auto result = json::parse(read.result_json);
    CHECK(registry.validate_output(*registry.find("object_analyze"), result));
    CHECK(result["mesh"]["unitsSuspicion"] == "inches");
    CHECK(result["features"]["holes"][0]["diameterMm"] == 5.2);
    CHECK(result["fit"]["instances"][0]["inside"] == true);
    CHECK_FALSE(result.contains("measurement"));

    const json measure{{"sessionId", session}, {"objectId", cube}, {"include", {"measure"}},
                       {"measure", {{"from", "f1-21-0-0-0"}, {"to", "f1-21-0-1-0"}}}};
    const auto measured = run(measure);
    REQUIRE(measured.state == ToolState::Succeeded);
    CHECK(json::parse(measured.result_json)["measurement"]["distanceMm"] == 20);

    // Any change to the project expires the handles. The fake decides that
    // (FakeWorkspace, like OrcaWorkspaceAdapter); what this checks is that the
    // coordinator reports it as feature_expired, not that the adapter expires.
    h.workspace.record_step_for_testing("Move");
    CHECK(run(measure).error->code == "feature_expired");

    CHECK(run(json{{"sessionId", session}, {"objectId", "999"}, {"include", {"mesh"}}}).state == ToolState::Failed);
    const auto& definition = *registry.find("object_analyze");
    CHECK_FALSE(registry.validate_call(definition, json{{"sessionId", session}, {"objectId", cube}, {"include", {"measure"}}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"sessionId", session}, {"objectId", cube}, {"include", {"mesh"}},
                                                        {"measure", {{"from", "a"}, {"to", "b"}}}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"sessionId", session}, {"objectId", cube}, {"include", {"regions", "regions"}}}.dump()).valid());

    const std::string inspect = h.coordinator.submit({"workspace_inspect", R"({"sections":["objects"]})"}, "m-2").action_id;
    h.coordinator.pump();
    const auto objects = json::parse(h.coordinator.find(inspect)->result_json);
    CHECK(registry.validate_output(*registry.find("workspace_inspect"), objects));
    REQUIRE(objects["objects"]["items"].size() == 1);
    CHECK(objects["objects"]["items"][0]["objectId"] == cube);
}

TEST_CASE("orientation candidates are scored as given, or as Orca proposes", "[tools][geometry]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const std::string session = std::to_string(h.workspace.snapshot().session.value());
    const std::string cube    = std::to_string(h.cube_id().value());
    Workspace::ObjectAnalysis analysis;
    analysis.orientations = std::vector<Workspace::OrientationOption>{{{0, 0, 1}, 1.5, 0, 400, {"f1-21-0-0-0"}},
                                                                      {{1, 0, 0}, 9.25, 120.5, 20, {}}};
    h.workspace.set_analysis_for_testing(h.cube_id(), analysis);
    auto run = [&h](const json& arguments) {
        const std::string id = h.coordinator.submit({"object_analyze", arguments.dump()}, "m-1").action_id;
        h.coordinator.pump();
        return *h.coordinator.find(id);
    };
    const auto own = run(json{{"sessionId", session}, {"objectId", cube}, {"include", {"orientations"}}});
    REQUIRE(own.state == ToolState::Succeeded);
    const auto result = json::parse(own.result_json);
    CHECK(registry.validate_output(*registry.find("object_analyze"), result));
    CHECK(result["orientations"][0]["facesDown"][0] == "f1-21-0-0-0");
    CHECK(h.workspace.last_candidates.empty());

    const auto given = run(json{{"sessionId", session}, {"objectId", cube}, {"include", {"orientations"}},
                                {"candidates", {{{"up", {0, 0, 1}}}, {{"faceDown", "f1-21-0-0-0"}}}}});
    REQUIRE(given.state == ToolState::Succeeded);
    REQUIRE(h.workspace.last_candidates.size() == 2);
    CHECK((*h.workspace.last_candidates[0].up)[2] == 1);
    CHECK(h.workspace.last_candidates[1].face_down == "f1-21-0-0-0");

    const auto& definition = *registry.find("object_analyze");
    CHECK_FALSE(registry.validate_call(definition, json{{"sessionId", session}, {"objectId", cube}, {"include", {"mesh"}},
                                                        {"candidates", {{{"up", {0, 0, 1}}}}}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"sessionId", session}, {"objectId", cube}, {"include", {"orientations"}},
                                                        {"candidates", {{{"up", {0, 1}}}}}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"sessionId", session}, {"objectId", cube}, {"include", {"orientations"}},
                                                        {"candidates", {{{"up", {0, 0, 1}}, {"faceDown", "x"}}}}}.dump()).valid());
}

TEST_CASE("a placement names mirror and scale, and auto-orient reports through the slicing section", "[tools][geometry]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const std::string session = std::to_string(h.workspace.snapshot().session.value());
    const std::string cube    = std::to_string(h.cube_id().value());
    auto submit = [&h](const json& arguments) { return ToolActivity(h.coordinator.submit({"object_place", arguments.dump()}, "m-1")); };

    const ToolActivity card = submit(json{{"sessionId", session}, {"objectId", cube}, {"scale", {2, 2, 2}},
                                          {"mirrorAxis", "x"}, {"rotateDegrees", {0, 0, 90}}, {"position", {100, 90}}});
    REQUIRE(card.state == ToolState::Running);
    CHECK(card.title == "Place cube-a: scale x2 y2 z2, mirror in x, rotate 0/0/90 degrees, move to 100, 90");
    h.pump_to_completion(card.action_id);
    const ToolActivity placed = *h.coordinator.find(card.action_id);
    REQUIRE(placed.state == ToolState::Succeeded);
    const auto result = json::parse(placed.result_json);
    CHECK(registry.validate_output(*registry.find("object_place"), result));
    CHECK(result["transform"]["positionMm"][0] == 100);
    CHECK_FALSE(result.contains("handle"));
    CHECK(h.workspace.last_placement.mirror_axis == "x");
    CHECK((*h.workspace.last_placement.scale)[1] == 2);

    // Auto-orient returns a handle; its end is read from the slicing section.
    const ToolActivity orient = submit(json{{"sessionId", session}, {"objectId", cube}, {"autoOrient", true}});
    h.pump_to_completion(orient.action_id);
    const auto oriented = json::parse(h.coordinator.find(orient.action_id)->result_json);
    REQUIRE(oriented["handle"] == orient.action_id);
    auto jobs = [&h]() {
        const std::string id = h.coordinator.submit({"workspace_inspect", R"({"sections":["slicing"]})"}, "m-2").action_id;
        h.coordinator.pump();
        const auto inspected = json::parse(h.coordinator.find(id)->result_json);
        CHECK(ToolRegistry::instance().validate_output(*ToolRegistry::instance().find("workspace_inspect"), inspected));
        return inspected["slicing"]["jobs"];
    };
    CHECK(jobs()[0]["state"] == "running");
    h.workspace.finish_job_for_testing(orient.action_id, "finished");
    CHECK(jobs()[0] == json{{"handle", orient.action_id}, {"kind", "orient"}, {"state", "finished"}, {"notPlaced", json::array()}});

    const auto& definition = *registry.find("object_place");
    const auto invalid = [&](json extra) {
        json arguments{{"sessionId", session}, {"objectId", cube}};
        arguments.update(extra);
        return !registry.validate_call(definition, arguments.dump()).valid();
    };
    CHECK(invalid(json::object()));
    CHECK(invalid(json{{"faceDown", "f1-21-0-0-0"}, {"autoOrient", true}}));
    CHECK(invalid(json{{"scale", {2, 2, 2}}, {"unitsFix", "inches"}}));
    CHECK(invalid(json{{"scale", {2, 0, 2}}}));
    CHECK(invalid(json{{"scaleTo", {{"axis", "w"}, {"sizeMm", 10}}}}));
    CHECK(invalid(json{{"position", {1, 2, 3}}}));
    CHECK(invalid(json{{"dropToBed", false}}));
    CHECK(invalid(json{{"instance", 0}}));
    CHECK_FALSE(invalid(json{{"instance", 0}, {"dropToBed", true}}));
}

TEST_CASE("an object a layout disabled reads as not printing", "[tools][layout]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const std::string session = std::to_string(h.workspace.snapshot().session.value());
    const std::string cube    = std::to_string(h.cube_id().value());
    const auto inspect_objects = [&](const std::string& message) {
        const std::string read =
            h.coordinator.submit({"workspace_inspect", json{{"sections", json::array({"objects"})}}.dump()}, message).action_id;
        h.coordinator.pump();
        REQUIRE(h.coordinator.find(read)->state == ToolState::Succeeded);
        const auto result = json::parse(h.coordinator.find(read)->result_json);
        CHECK(registry.validate_output(*registry.find("workspace_inspect"), result));
        return result["objects"]["items"][0];
    };
    CHECK(inspect_objects("m-1")["printable"] == true);
    CHECK_FALSE(inspect_objects("m-2").contains("printableInstanceCount"));

    const ToolActivity disable = h.coordinator.submit(
        {"plate_layout", json{{"sessionId", session}, {"objects", {{{"objectId", cube}, {"enabled", false}}}}}.dump()}, "m-3");
    h.pump_to_completion(disable.action_id);
    REQUIRE(h.coordinator.find(disable.action_id)->state == ToolState::Succeeded);
    const json row = inspect_objects("m-4");
    CHECK(row["printable"] == false);
    CHECK(row["printableInstanceCount"] == 0);
}

TEST_CASE("a layout names every change and arranges as a job", "[tools][layout]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const auto snapshot = h.workspace.snapshot();
    const std::string session = std::to_string(snapshot.session.value());
    const std::string cube    = std::to_string(h.cube_id().value());
    const std::string plate   = std::to_string(snapshot.plates[0].id.value());
    json layout{{"sessionId", session},
                {"objects", {{{"objectId", cube}, {"quantity", 3}, {"name", "leg"}}}},
                {"plates", {{{"name", "Second"}, {"bedType", "Cool Plate"}}}},
                {"arrange", {{"spacingMm", 5}}}};
    // A plate type the project does not print on is a plate the user puts in.
    const ToolActivity unconfirmed = h.coordinator.submit({"plate_layout", layout.dump()}, "m-1");
    REQUIRE(unconfirmed.state == ToolState::Failed);
    CHECK(unconfirmed.error->code == "needs_step");
    CHECK(json::parse(unconfirmed.error->details_json)["needsUserConfirmation"] ==
          json::array({{{"kind", "plate"}, {"from", ""}, {"to", "Cool Plate"}}}));
    CHECK_FALSE(h.workspace.last_layout.arrange);
    layout["userConfirmed"] = true;
    const ToolActivity card = h.coordinator.submit({"plate_layout", layout.dump()}, "m-1");
    REQUIRE(card.state == ToolState::Running);
    CHECK(card.title == "Lay out: cube-a x3, rename cube-a to leg, add a plate, name a new plate Second, "
                        "a new plate on Cool Plate, arrange all plates");
    h.pump_to_completion(card.action_id);
    const ToolActivity done = *h.coordinator.find(card.action_id);
    REQUIRE(done.state == ToolState::Succeeded);
    const auto result = json::parse(done.result_json);
    CHECK(registry.validate_output(*registry.find("plate_layout"), result));
    CHECK(result["objects"]["items"][0]["instanceCount"] == 3);
    CHECK(result["objects"]["items"][0]["name"] == "leg");
    CHECK(result["addedPlateIds"].size() == 1);
    CHECK(result["handle"] == card.action_id);
    REQUIRE(h.workspace.last_layout.arrange);
    CHECK(*h.workspace.last_layout.arrange->spacing == 5);
    CHECK(h.workspace.snapshot().jobs.back().kind == "arrange");

    const auto& definition = *registry.find("plate_layout");
    const auto invalid = [&](json extra) {
        json arguments{{"sessionId", session}};
        arguments.update(extra);
        return !registry.validate_call(definition, arguments.dump()).valid();
    };
    CHECK(invalid(json::object()));
    CHECK(invalid(json{{"objects", {{{"objectId", cube}}}}}));
    CHECK(invalid(json{{"objects", {{{"objectId", cube}, {"quantity", 0}}}}}));
    CHECK(invalid(json{{"objects", {{{"objectId", cube}, {"quantity", 2}}, {{"objectId", cube}, {"quantity", 3}}}}}));
    CHECK(invalid(json{{"plates", {{{"plateId", plate}}}}}));
    CHECK(invalid(json{{"arrange", {{"spacingMm", -1}}}}));
    CHECK_FALSE(invalid(json{{"arrange", json::object()}}));
    CHECK_FALSE(invalid(json{{"plates", json::array({json::object()})}}));
    CHECK(invalid(json{{"userConfirmed", true}}));
    CHECK(invalid(json{{"arrange", json::object()}, {"userConfirmed", "yes"}}));

    // The plate type a plate already prints on needs no yes: its own, else
    // the project's.
    Workspace::ConfiguredPrinter configured;
    configured.plate_type = "Textured PEI Plate";
    h.workspace.set_configured_printer_for_testing(configured);
    const ToolActivity same = h.coordinator.submit(
        {"plate_layout", json{{"sessionId", session}, {"plates", {{{"plateId", plate}, {"bedType", "textured pei plate"}}}}}.dump()}, "m-2");
    CHECK(same.state == ToolState::Running);
}

TEST_CASE("a file import names its path and a delete names what goes", "[tools][import][delete]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const std::string session = std::to_string(h.workspace.snapshot().session.value());
    const std::string cube    = std::to_string(h.cube_id().value());
    const std::filesystem::path folder = std::filesystem::temp_directory_path() /
        ("jusprin-import-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(folder);
    const std::string model = (folder / "bracket.stl").u8string();
    std::ofstream(folder / "bracket.stl") << "solid bracket\nendsolid bracket\n";

    CHECK(h.coordinator.submit({"object_import_file", json{{"sessionId", session}, {"path", (folder / "none.stl").u8string()}}.dump()}, "m-1")
              .error->code == "invalid_arguments");
    h.workspace.m_load_messages = {{"JusPrin - Object too small", "maybe in meters or inches", {"yes", "no"}, "no", true}};
    const ToolActivity import_action = h.coordinator.submit(
        {"object_import_file", json{{"sessionId", session}, {"path", model}, {"unitConversion", "inches"}}.dump()}, "m-2");
    CHECK(import_action.title == "Import " + model);
    h.pump_to_completion(import_action.action_id);
    const ToolActivity imported = *h.coordinator.find(import_action.action_id);
    REQUIRE(imported.state == ToolState::Succeeded);
    const auto result = json::parse(imported.result_json);
    CHECK(registry.validate_output(*registry.find("object_import_file"), result));
    CHECK(result["objectIds"].size() == 1);
    CHECK(result["report"]["messages"]["items"][0]["answer"] == "no");
    CHECK(result["report"]["projectOpened"] == false);
    CHECK(h.workspace.last_import.path == model);
    CHECK(h.workspace.last_import.units == Workspace::UnitChoice::Inches);
    const std::string bracket = result["objectIds"][0];

    const ToolActivity removal = h.coordinator.submit(
        {"project_delete_items", json{{"sessionId", session},
                                      {"items", {{{"objectId", bracket}}, {{"objectId", cube}, {"instance", 0}},
                                                 {{"plateId", std::to_string(h.workspace.snapshot().plates[0].id.value())}}}}}.dump()}, "m-3");
    REQUIRE(removal.state == ToolState::Running);
    CHECK(removal.action_class == ActionClass::Destructive);
    CHECK(removal.title == "Delete bracket, copy 1 of cube-a, Plate 1");
    h.pump_to_completion(removal.action_id);
    const ToolActivity removed = *h.coordinator.find(removal.action_id);
    REQUIRE(removed.state == ToolState::Succeeded);
    CHECK(registry.validate_output(*registry.find("project_delete_items"), json::parse(removed.result_json)));
    REQUIRE(h.workspace.last_delete.size() == 3);
    CHECK(h.workspace.last_delete[0].kind == Workspace::DeleteItem::Kind::Object);
    CHECK(h.workspace.last_delete[1].kind == Workspace::DeleteItem::Kind::Instance);
    CHECK(h.workspace.last_delete[2].kind == Workspace::DeleteItem::Kind::Plate);

    const auto& definition = *registry.find("project_delete_items");
    CHECK_FALSE(registry.validate_call(definition, json{{"sessionId", session}, {"items", json::array()}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"sessionId", session},
                                                        {"items", {{{"objectId", cube}, {"partId", "1"}, {"instance", 0}}}}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(definition, json{{"sessionId", session}, {"items", {{{"plateId", "1"}, {"objectId", cube}}}}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(*registry.find("object_import_file"), json{{"sessionId", session}, {"path", model}, {"oversized", "huge"}}.dump()).valid());
    std::filesystem::remove_all(folder);
}

TEST_CASE("settings search can keep only writable or unsaved settings", "[tools][settings]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    h.workspace.set_setting_for_testing("brim_width", "8");
    auto search = [&h](const json& arguments) {
        const std::string id = h.coordinator.submit({"settings_search", arguments.dump()}, "m-1").action_id;
        h.coordinator.pump();
        const auto result = json::parse(h.coordinator.find(id)->result_json);
        CHECK(ToolRegistry::instance().validate_output(*ToolRegistry::instance().find("settings_search"), result));
        std::vector<std::string> keys;
        for (const auto& item : result["items"]) keys.push_back(item["key"]);
        return keys;
    };
    CHECK(search(json{{"scope", "process"}, {"query", ""}, {"changedOnly", true}}) == std::vector<std::string>{"brim_width"});
    const auto writable = search(json{{"scope", "process"}, {"query", ""}, {"writable", true}, {"limit", 25}});
    CHECK(std::find(writable.begin(), writable.end(), "post_process") == writable.end());
    CHECK(std::find(writable.begin(), writable.end(), "layer_height") != writable.end());
    CHECK_FALSE(registry.validate_call(*registry.find("settings_search"), R"({"scope":"process","query":"","writable":"yes"})").valid());
}

TEST_CASE("the settings tools turn spiral vase on with the values it needs", "[tools][settings]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    auto run = [&h](const std::string& tool, const json& arguments) {
        const std::string id = h.coordinator.submit({tool, arguments.dump()}, "m-1").action_id;
        h.coordinator.pump();
        return json::parse(h.coordinator.find(id)->result_json);
    };
    const auto found = run("settings_search", json{{"scope", "process"}, {"query", "spiral vase"}, {"writable", true}});
    REQUIRE(found["items"].size() == 1);
    CHECK(found["items"][0]["key"] == "spiral_mode");

    // Alone it is refused, and the refusal says what to send with it.
    const auto alone = run("settings_preview_patch", json{{"scope", "process"}, {"changes", {{"spiral_mode", true}}}});
    CHECK(registry.validate_output(*registry.find("settings_preview_patch"), alone));
    CHECK_FALSE(alone["valid"].get<bool>());
    CHECK(alone["issues"][0]["code"] == "incompatible_settings");
    CHECK(alone["issues"][0]["message"].get<std::string>().find("wall_loops=1") != std::string::npos);

    const json vase{{"spiral_mode", true}, {"wall_loops", 1}, {"top_shell_layers", 0}, {"sparse_infill_density", 0}};
    const auto preview = run("settings_preview_patch", json{{"scope", "process"}, {"changes", vase}});
    REQUIRE(preview["valid"].get<bool>());
    const ToolActivity pending = h.coordinator.submit(
        {"settings_apply_patch", json{{"scope", "process"}, {"changes", vase}, {"expectedSessionId", preview["sessionId"]},
                                      {"expectedRevision", preview["revision"]}}.dump()}, "m-2");
    REQUIRE(pending.state == ToolState::Running);
    h.pump_to_completion(pending.action_id);
    const auto applied = json::parse(h.coordinator.find(pending.action_id)->result_json);
    CHECK(registry.validate_output(*registry.find("settings_apply_patch"), applied));
    CHECK(applied["applied"] == true);
    CHECK(applied["projectUndo"] == false);
    CHECK(run("settings_get", json{{"scope", "process"}, {"keys", {"spiral_mode"}}})["items"][0]["value"] == "1");
}

TEST_CASE("settings tools read and write one object's overrides", "[tools][settings]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const std::string cube = std::to_string(h.cube_id().value());
    const json target{{"objectId", cube}};
    auto run = [&h](const std::string& tool, const json& arguments) {
        const std::string id = h.coordinator.submit({tool, arguments.dump()}, "m-1").action_id;
        h.coordinator.pump();
        return *h.coordinator.find(id);
    };
    auto read_walls = [&](const json& arguments) {
        const auto result = json::parse(run("settings_get", arguments).result_json);
        CHECK(registry.validate_output(*registry.find("settings_get"), result));
        return result["items"][0];
    };

    CHECK(read_walls(json{{"scope", "object"}, {"keys", {"wall_loops"}}, {"target", target}}) ==
          json{{"key", "wall_loops"}, {"value", "2"}, {"type", "integer"}, {"label", "Wall loops"}, {"unit", ""},
               {"differsFromPreset", false}, {"differsFromSystem", false}, {"writable", true}, {"overridden", false}});

    const auto scope = json::parse(run("settings_preview_patch", json{{"scope", "object"}, {"changes", {{"skirt_loops", 2}}}, {"target", target}}).result_json);
    CHECK_FALSE(scope["valid"].get<bool>());
    CHECK(scope["issues"][0]["code"] == "unsupported_scope");

    const auto snapshot = h.workspace.snapshot();
    json apply{{"scope", "object"}, {"changes", {{"wall_loops", 4}}}, {"target", target},
               {"expectedSessionId", std::to_string(snapshot.session.value())}, {"expectedRevision", snapshot.revision}};
    // The person reads the title in their language; the model reads English.
    install_plural_translator([](const char* singular, const char*, unsigned) { return "<" + std::string(singular) + ">"; });
    const ToolActivity pending = h.coordinator.submit({"settings_apply_patch", apply.dump()}, "m-2");
    install_plural_translator(nullptr);
    REQUIRE(pending.state == ToolState::Running);
    CHECK(pending.title == "Change 1 setting of " + snapshot.plates[0].objects[0].name + ": wall_loops");
    CHECK(pending.shown_title == "<Change 1 setting of " + snapshot.plates[0].objects[0].name + ": wall_loops>");
    h.pump_to_completion(pending.action_id);
    const auto applied = json::parse(h.coordinator.find(pending.action_id)->result_json);
    CHECK(registry.validate_output(*registry.find("settings_apply_patch"), applied));
    CHECK(applied["projectUndo"] == true);
    CHECK(applied["changes"][0] == json{{"key", "wall_loops"}, {"before", "2"}, {"after", "4"}});
    CHECK(h.workspace.snapshot().can_undo);

    CHECK(read_walls(json{{"scope", "object"}, {"keys", {"wall_loops"}}, {"target", target}})["overridden"] == true);
    CHECK(read_walls(json{{"scope", "object"}, {"keys", {"wall_loops"}}, {"target", target}})["value"] == "4");
    CHECK_FALSE(read_walls(json{{"scope", "process"}, {"keys", {"wall_loops"}}}).contains("overridden"));
    CHECK(read_walls(json{{"scope", "process"}, {"keys", {"wall_loops"}}})["value"] == "2");

    const auto missing = run("settings_get", json{{"scope", "object"}, {"keys", {"wall_loops"}}, {"target", {{"objectId", "987654"}}}});
    CHECK(missing.state == ToolState::Failed);
    CHECK(missing.error->code == "not_found");

    for (const char* bad : {R"({"scope":"object","keys":["wall_loops"],"target":{"objectId":5}})",
                            R"({"scope":"object","keys":["wall_loops"],"target":{"objectId":"5","plate":"1"}})",
                            R"({"scope":"object","changes":{"wall_loops":3},"target":{}})"})
        CHECK_FALSE(registry.validate_call(*registry.find(std::string(bad).find("keys") != std::string::npos ? "settings_get" : "settings_preview_patch"), bad).valid());
}

TEST_CASE("a printer preset OrcaSlicer ships is saved as a copy, which is used in its place", "[tools][settings]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    auto run = [&h](const std::string& tool, const json& arguments) {
        const std::string id = h.coordinator.submit({tool, arguments.dump()}, "m-1").action_id;
        h.coordinator.pump();
        return *h.coordinator.find(id);
    };
    const json printer{{"preset", "Fixture printer"}};
    const json changes{{"machine_start_gcode", "G28\nG29"}};

    // Saving over the shipped preset is refused, and the refusal names the
    // copy Orca's own Save would offer.
    const auto own = json::parse(run("settings_preview_patch", json{{"scope", "printer"}, {"target", printer}, {"changes", changes},
                                                                    {"persistAs", "Fixture printer"}}).result_json);
    CHECK(registry.validate_output(*registry.find("settings_preview_patch"), own));
    CHECK_FALSE(own["valid"].get<bool>());
    CHECK(own["issues"][0]["code"] == "read_only_preset");
    CHECK(own["issues"][0]["suggestions"] == json::array({"Fixture printer - Copy"}));
    CHECK(own["presetName"] == "Fixture printer");

    const auto snapshot = h.workspace.snapshot();
    const json apply{{"scope", "printer"}, {"target", printer}, {"changes", changes}, {"persistAs", "Fixture printer - Copy"},
                     {"expectedSessionId", std::to_string(snapshot.session.value())}, {"expectedRevision", snapshot.revision}};
    const ToolActivity pending = h.coordinator.submit({"settings_apply_patch", apply.dump()}, "m-2");
    REQUIRE(pending.state == ToolState::Running);
    CHECK(pending.title == "Change 1 setting of \"Fixture printer\": machine_start_gcode; save as \"Fixture printer - Copy\"");
    h.pump_to_completion(pending.action_id);
    const auto applied = json::parse(h.coordinator.find(pending.action_id)->result_json);
    CHECK(registry.validate_output(*registry.find("settings_apply_patch"), applied));
    CHECK(applied["savedAs"] == "Fixture printer - Copy");
    CHECK(applied["projectUndo"] == false);

    auto& fixture = h.workspace.settings_for_testing();
    CHECK(fixture.selected_printer == "Fixture printer - Copy");

    // A new nozzle size is a nozzle the user fits: the preview says so, and
    // the change applies only with their yes.
    const json nozzle{{"scope", "printer"}, {"target", {{"preset", "Fixture printer - Copy"}}}, {"changes", {{"nozzle_diameter", "0.6"}}}};
    const auto warned = json::parse(run("settings_preview_patch", nozzle).result_json);
    CHECK(registry.validate_output(*registry.find("settings_preview_patch"), warned));
    REQUIRE(warned["warnings"].size() == 1);
    CHECK(warned["warnings"][0]["code"] == "needs_user_confirmation");
    CHECK(warned["warnings"][0]["message"].get<std::string>().find("nozzle, 0.4 to 0.6") != std::string::npos);
    const auto now = h.workspace.snapshot();
    json fit = nozzle;
    fit["expectedSessionId"] = std::to_string(now.session.value());
    fit["expectedRevision"]  = now.revision;
    CHECK(h.coordinator.submit({"settings_apply_patch", fit.dump()}, "m-3").error->code == "needs_step");
    fit["userConfirmed"] = true;
    CHECK(h.coordinator.submit({"settings_apply_patch", fit.dump()}, "m-3").state == ToolState::Running);
    CHECK(fixture.printers.at("Fixture printer - Copy").saved.at("machine_start_gcode") == "G28\nG29");
    CHECK(fixture.printers.at("Fixture printer").saved.at("machine_start_gcode") == "G28");
}

TEST_CASE("a preset that is not being edited changes only by being saved", "[tools][settings]")
{
    Harness h;
    auto preview = [&h](const json& arguments) {
        const std::string id = h.coordinator.submit({"settings_preview_patch", arguments.dump()}, "m-1").action_id;
        h.coordinator.pump();
        return json::parse(h.coordinator.find(id)->result_json);
    };
    const json garage{{"preset", "Garage printer"}};
    const json changes{{"machine_start_gcode", "G28 ; mine"}};
    CHECK(preview(json{{"scope", "printer"}, {"target", garage}, {"changes", changes}})["issues"][0]["code"] == "not_selected");
    // In place, as a nozzle change is; a copy would be a second printer.
    CHECK(preview(json{{"scope", "printer"}, {"target", garage}, {"changes", changes}, {"persistAs", "Garage printer"}})["valid"] == true);
    CHECK(preview(json{{"scope", "printer"}, {"target", garage}, {"changes", changes}, {"persistAs", "Garage two"}})["issues"][0]["code"] ==
          "not_selected");
    CHECK(preview(json{{"scope", "printer"}, {"target", garage}, {"changes", changes}, {"persistAs", "Fixture printer"}})["issues"][0]["code"] ==
          "name_taken");

    // A filament in the project is opened where the sidebar opens it, which
    // drops the unsaved edits of the one being edited; preview says so.
    const json petg{{"preset", "Fixture PETG"}};
    const json hotter{{"nozzle_temperature", "250"}};
    CHECK(preview(json{{"scope", "filament"}, {"target", petg}, {"changes", hotter}, {"persistAs", "Fixture PETG - Copy"}})["valid"] == true);
    auto& fixture = h.workspace.settings_for_testing();
    fixture.filaments.at("Fixture PLA").values["nozzle_temperature"] = "215";
    CHECK(preview(json{{"scope", "filament"}, {"target", petg}, {"changes", hotter}, {"persistAs", "Fixture PETG - Copy"}})["warnings"][0]["code"] ==
          "discards_unsaved_edits");
    fixture.filaments.at("Fixture PLA").values["nozzle_temperature"] = "210";

    // The filament Orca is editing takes an unsaved change, as the process does.
    const auto unsaved = preview(json{{"scope", "filament"}, {"target", {{"preset", "Fixture PLA"}}}, {"changes", hotter}});
    CHECK(unsaved["valid"] == true);
    CHECK(unsaved["changes"][0] == json{{"key", "nozzle_temperature"}, {"before", "210"}, {"after", "250"}});
    // One code for OrcaSlicer's own read-only settings and for the fork's
    // blocked keys: the next step is the same for both (choose another key),
    // so the two are deliberately not told apart.
    CHECK(preview(json{{"scope", "printer"}, {"target", {{"preset", "Fixture printer"}}}, {"changes", {{"printhost_apikey", "key"}}}, {"persistAs", "x"}})["issues"][0]["code"] ==
          "unsupported_setting_mutation");
    // Which printers a filament fits is a setting like any other.
    CHECK(preview(json{{"scope", "filament"}, {"target", petg}, {"changes", {{"compatible_printers", "Any"}}}, {"persistAs", "x"}})["changes"][0]["key"] ==
          "compatible_printers");

    const std::string id = h.coordinator.submit({"settings_get", json{{"scope", "printer"}, {"target", {{"preset", "Nope"}}},
                                                                     {"keys", {"machine_start_gcode"}}}.dump()}, "m-2").action_id;
    h.coordinator.pump();
    CHECK(h.coordinator.find(id)->state == ToolState::Failed);
    CHECK(h.coordinator.find(id)->error->code == "unknown_preset");
}

TEST_CASE("settings_get never returns a printer's connection credentials", "[tools][settings]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const json arguments{{"scope", "printer"}, {"target", {{"preset", "Garage printer"}}}, {"keys", {"machine_start_gcode", "printhost_apikey"}}};
    const std::string id = h.coordinator.submit({"settings_get", arguments.dump()}, "m-1").action_id;
    h.coordinator.pump();
    const ToolActivity read = *h.coordinator.find(id);
    REQUIRE(read.state == ToolState::Succeeded);
    CHECK(read.result_json.find(Workspace::FakeSettings::kFakeHostKey) == std::string::npos);
    const json result = json::parse(read.result_json);
    CHECK(registry.validate_output(*registry.find("settings_get"), result));
    REQUIRE(result["items"].size() == 1);
    CHECK(result["items"][0]["key"] == "machine_start_gcode");
    REQUIRE(result["unknownKeys"].size() == 1);
    CHECK(result["unknownKeys"][0]["key"] == "printhost_apikey");
    CHECK(result["unknownKeys"][0]["code"] == "withheld_setting");

    const std::string search = h.coordinator.submit({"settings_search", json{{"scope", "printer"}, {"target", {{"preset", "Garage printer"}}},
                                                                            {"query", "printhost_apikey"}}.dump()}, "m-1").action_id;
    h.coordinator.pump();
    const ToolActivity found = *h.coordinator.find(search);
    REQUIRE(found.state == ToolState::Succeeded);
    CHECK(json::parse(found.result_json)["items"][0]["key"] == "printhost_apikey");
    CHECK(found.result_json.find(Workspace::FakeSettings::kFakeHostKey) == std::string::npos);
}

TEST_CASE("saving a copy of a project filament puts the copy in its slot", "[tools][settings]")
{
    Harness h;
    const auto snapshot = h.workspace.snapshot();
    const json apply{{"scope", "filament"}, {"target", {{"preset", "Fixture PETG"}}}, {"changes", {{"nozzle_temperature", "250"}}},
                     {"persistAs", "Fixture PETG - Copy"}, {"expectedSessionId", std::to_string(snapshot.session.value())},
                     {"expectedRevision", snapshot.revision}};
    const ToolActivity pending = h.coordinator.submit({"settings_apply_patch", apply.dump()}, "m-1");
    REQUIRE(pending.state == ToolState::Running);
    h.pump_to_completion(pending.action_id);
    REQUIRE(h.coordinator.find(pending.action_id)->state == ToolState::Succeeded);
    auto& fixture = h.workspace.settings_for_testing();
    CHECK(fixture.filament_slots == std::vector<std::string>{"Fixture PLA", "Fixture PETG - Copy"});
    CHECK(fixture.selected_filament == "Fixture PETG - Copy");
    CHECK(fixture.filaments.at("Fixture PETG").saved.at("nozzle_temperature") == "240");
    // Filament values are not the project's process edits.
    CHECK(h.workspace.snapshot().preset_deltas.empty());
}

TEST_CASE("region annotations are applied, read back with their status, regenerated and deleted", "[tools][regions]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    const auto& registry = ToolRegistry::instance();
    const std::string session = std::to_string(h.workspace.snapshot().session.value());
    const std::string cube    = std::to_string(h.cube_id().value());
    h.workspace.set_analysis_for_testing(h.cube_id(), {});
    auto run = [&h](const std::string& tool, const json& arguments) {
        const ToolActivity submitted = h.coordinator.submit({tool, arguments.dump()}, "m-1");
        h.pump_to_completion(submitted.action_id);
        return *h.coordinator.find(submitted.action_id);
    };
    auto regions = [&]() {
        const auto done = run("object_analyze", json{{"sessionId", session}, {"objectId", cube}, {"include", {"regions"}}});
        REQUIRE(done.state == ToolState::Succeeded);
        const auto result = json::parse(done.result_json);
        CHECK(registry.validate_output(*registry.find("object_analyze"), result));
        return result["regions"]["items"];
    };

    const json annotate{{"sessionId", session},
                        {"regions", {{{"objectId", cube}, {"kind", "precision_hole"}, {"geometry", {{"type", "hole"}, {"handle", "f1-21-0-1-0"}}}},
                                     {{"objectId", cube}, {"kind", "hidden"}, {"geometry", {{"type", "face"}, {"handle", "f1-21-0-0-0"}}}}}}};
    const ToolActivity pending = h.coordinator.submit({"object_mark_region", annotate.dump()}, "m-2");
    REQUIRE(pending.state == ToolState::Running);
    CHECK(pending.title.find("r1 precision hole, hole of 5 mm on") != std::string::npos);
    CHECK(pending.title.find("support blocker volume") != std::string::npos);
    CHECK(pending.title.find("r2 hidden") != std::string::npos);
    h.pump_to_completion(pending.action_id);
    const auto annotated = *h.coordinator.find(pending.action_id);
    REQUIRE(annotated.state == ToolState::Succeeded);
    const auto result = json::parse(annotated.result_json);
    CHECK(registry.validate_output(*registry.find("object_mark_region"), result));
    CHECK(result["projectUndo"] == true);
    CHECK(result["regions"][1]["artifacts"] == json::array({"seam enforcer paint on 3 facets"}));
    REQUIRE(store.regions().size() == 2);
    CHECK(store.regions()[0].provenance == "user_confirmed");

    auto listed = regions();
    REQUIRE(listed.size() == 2);
    CHECK(listed[0]["regionId"] == "r1");
    CHECK(listed[0]["bindingLost"] == false);
    CHECK(listed[0]["artifactsMissing"] == false);

    // Undo took the artifacts, a mesh edit took the geometry; the records stay.
    h.workspace.drop_region_artifacts_for_testing("r1");
    h.workspace.unbind_region_for_testing("r2");
    listed = regions();
    CHECK(listed[0]["artifactsMissing"] == true);
    CHECK(listed[1]["bindingLost"] == true);

    // Regenerating by id keeps the record and brings the artifacts back.
    CHECK(run("object_mark_region", json{{"sessionId", session}, {"regions", {{{"regionId", "r1"}}}}}).state == ToolState::Succeeded);
    CHECK(regions()[0]["artifactsMissing"] == false);
    CHECK(store.regions().size() == 2);

    const auto refused = h.coordinator.submit({"object_mark_region", json{{"sessionId", session},
        {"regions", {{{"objectId", cube}, {"kind", "precision_hole"}, {"geometry", {{"type", "face"}, {"handle", "f1-21-0-0-0"}}}}}}}.dump()}, "m-3");
    CHECK(refused.state == ToolState::Failed);
    CHECK(refused.error->code == "invalid_arguments");
    CHECK(h.coordinator.submit({"object_mark_region", json{{"sessionId", session}, {"regions", {{{"regionId", "r9"}}}}}.dump()}, "m-4")
              .error->code == "not_found");
    for (const json& bad : {json{{"sessionId", session}, {"regions", json::array()}},
                            json{{"sessionId", session}, {"regions", {{{"objectId", cube}, {"kind", "hidden"}}}}},
                            json{{"sessionId", session}, {"regions", {{{"objectId", cube}, {"kind", "hidden"},
                                                                     {"geometry", {{"type", "direction"}, {"vector", {0, 0, 1}}}}}}}},
                            json{{"sessionId", session}, {"regions", {{{"objectId", cube}, {"kind", "reinforce"},
                                                                     {"geometry", {{"type", "box"}, {"center", {0, 0, 0}}}}}}}}})
        CHECK_FALSE(registry.validate_call(*registry.find("object_mark_region"), bad.dump()).valid());
    CHECK(registry.validate_call(*registry.find("object_mark_region"),
                                 json{{"sessionId", session}, {"regions", {{{"objectId", cube}, {"kind", "reinforce"}, {"settings", {{"wall_loops", 6}}},
                                                                           {"geometry", {{"type", "box"}, {"center", {0, 0, 0}}, {"sizeMm", {5, 5, 5}}}}}}}}.dump())
              .arguments_json.find("\"wall_loops\":\"6\"") != std::string::npos);

    const ToolActivity removal = h.coordinator.submit({"project_delete_items", json{{"sessionId", session}, {"items", {{{"regionId", "r2"}}}}}.dump()}, "m-5");
    CHECK(removal.title.find("region r2 (hidden") != std::string::npos);
    h.pump_to_completion(removal.action_id);
    const auto removed = json::parse(h.coordinator.find(removal.action_id)->result_json);
    CHECK(registry.validate_output(*registry.find("project_delete_items"), removed));
    CHECK(removed["removedRegions"] == json::array({"r2"}));
    REQUIRE(store.regions().size() == 1);
    CHECK(store.regions()[0].id == "r1");
    const ToolActivity gone = run("project_delete_items", json{{"sessionId", session}, {"items", {{{"regionId", "r1"}}, {{"regionId", "r2"}}}}});
    CHECK(gone.error->code == "not_found");
    CHECK(gone.error->message == "Not a region of the project: r2. Nothing was deleted; read object_analyze's regions section.");
}

TEST_CASE("region records survive the project document round trip", "[tools][regions][persistence]")
{
    ProjectStateDocument document;
    Workspace::RegionRecord record;
    record.id          = "r3";
    record.kind        = "no_support";
    record.object_name = "tee";
    record.part_facets = {224};
    record.geometry.type     = "hole";
    record.geometry.center   = {0, 0, 28};
    record.geometry.normal   = {0, -1, 0};
    record.geometry.diameter = 10;
    record.geometry.length   = 20;
    record.artifacts = {{"volume", "support_blocker", "", "JusPrin r3 support blocker", 0, {}},
                        {"paint", "seam", "blocker", "", 0, {4, 5}}};
    const auto stored = document.set_regions({record}, "2026-09-16T00:00:00Z");
    REQUIRE(stored[0].seq > 0);
    ProjectStateDocument reloaded;
    REQUIRE(reloaded.load(document.dump()) != ProjectStateDocument::LoadResult::Corrupt);
    const auto loaded = reloaded.regions();
    REQUIRE(loaded.size() == 1);
    CHECK(loaded[0].id == "r3");
    CHECK(loaded[0].geometry.center[2] == 28);
    CHECK(loaded[0].geometry.length == 20);
    CHECK(loaded[0].artifacts[1].facets == std::vector<int>{4, 5});
    CHECK(loaded[0].artifacts[0].name == "JusPrin r3 support blocker");
    CHECK(loaded[0].updated_at == "2026-09-16T00:00:00Z");
}

TEST_CASE("objects are divided after a preview, merged and repaired, and unbound regions are listed", "[tools][reshape]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    const auto& registry = ToolRegistry::instance();
    const std::string session = std::to_string(h.workspace.snapshot().session.value());
    const std::string cube    = std::to_string(h.cube_id().value());
    auto run = [&h, &registry](const std::string& tool, const json& arguments) {
        const ToolActivity submitted = h.coordinator.submit({tool, arguments.dump()}, "m-1");
        h.pump_to_completion(submitted.action_id);
        const ToolActivity done = *h.coordinator.find(submitted.action_id);
        if (done.state == ToolState::Succeeded)
            CHECK(registry.validate_output(*registry.find(tool), json::parse(done.result_json)));
        return std::make_pair(submitted, done);
    };
    const json plane{{"sessionId", session}, {"objectId", cube},
                     {"plane", {{"point", {0, 0, 10}}, {"normal", {0, 0, 1}}}}};

    const auto [previewed, preview] = run("object_divide_preview", plane);
    const auto previewed_result = json::parse(preview.result_json);
    CHECK(previewed_result["pieces"].size() == 2);
    CHECK_FALSE(previewed_result["pieces"][0].contains("objectId"));
    CHECK(previewed_result["overhangAreaAfterMm2"] == 25);
    CHECK(h.workspace.snapshot().plates[0].objects.size() == 1);

    const auto [submitted, divided] = run("object_divide", plane);
    CHECK(submitted.title == "Cut " + h.workspace.snapshot().plates[0].objects[0].name +
                                " by the plane through (0, 0, 10) facing (0, 0, 1), keeping both pieces: 20 x 20 x 10 mm, 20 x 20 x 10 mm");
    const auto divided_result = json::parse(divided.result_json);
    REQUIRE(divided_result["pieces"].size() == 2);
    CHECK(divided_result["pieces"][1].contains("objectId"));
    CHECK(h.workspace.snapshot().plates[0].objects.size() == 2);

    const std::string upper = divided_result["pieces"][1]["objectId"];
    const auto [merge_card, merged] = run("object_merge", json{{"sessionId", session}, {"objectIds", {cube, upper}}});
    CHECK(merge_card.title.find("Merge ") == 0);
    CHECK(merge_card.title.find(" and ") != std::string::npos);
    const std::string assembly = json::parse(merged.result_json)["objectId"];
    CHECK(h.workspace.snapshot().plates[0].objects.size() == 1);
    CHECK(std::to_string(h.workspace.snapshot().plates[0].objects[0].id.value()) == assembly);

    const auto [repair_card, repaired] = run("object_repair", json{{"sessionId", session}, {"objectId", assembly}});
    CHECK(repair_card.title == "Repair the mesh of Assembly");
    const auto repaired_result = json::parse(repaired.result_json);
    CHECK(repaired_result["changed"] == true);
    CHECK(repaired_result["openEdges"] == json{{"before", 2}, {"after", 0}});
    CHECK(json::parse(run("object_repair", json{{"sessionId", session}, {"objectId", assembly}}).second.result_json)["changed"] == false);

    // A region bound to the divided object is reported by the preview.
    h.workspace.set_analysis_for_testing(h.workspace.snapshot().plates[0].objects[0].id, {});
    CHECK(run("object_mark_region", json{{"sessionId", session},
                                      {"regions", {{{"objectId", assembly}, {"kind", "hidden"},
                                                    {"geometry", {{"type", "face"}, {"handle", "f1-0-0-0-0"}}}}}}}).second.state == ToolState::Succeeded);
    const json split{{"sessionId", session}, {"objectId", assembly}, {"shells", "objects"}};
    CHECK(json::parse(run("object_divide_preview", split).second.result_json)["regionsUnbound"] == json::array({"r1"}));
    h.workspace.unbind_region_for_testing("r1");
    CHECK(json::parse(run("object_divide", split).second.result_json)["regionsUnbound"] == json::array());

    for (const json& bad : {json{{"sessionId", session}, {"objectId", cube}},
                            json{{"sessionId", session}, {"objectId", cube}, {"shells", "objects"}, {"plane", {{"point", {0, 0, 0}}, {"normal", {0, 0, 1}}}}},
                            json{{"sessionId", session}, {"objectId", cube}, {"plane", {{"point", {0, 0}}, {"normal", {0, 0, 1}}}}},
                            json{{"sessionId", session}, {"objectId", cube}, {"plane", {{"point", {0, 0, 0}}, {"normal", {0, 0, 1}}, {"keep", "middle"}}}}})
        CHECK_FALSE(registry.validate_call(*registry.find("object_divide"), bad.dump()).valid());
    CHECK_FALSE(registry.validate_call(*registry.find("object_merge"), json{{"sessionId", session}, {"objectIds", {cube, cube}}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(*registry.find("object_merge"), json{{"sessionId", session}, {"objectIds", {cube}}}.dump()).valid());
}

TEST_CASE("shapes are added to an object as parts and negative parts in one undo step", "[tools][shapes]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    const auto& registry = ToolRegistry::instance();
    const std::string session = std::to_string(h.workspace.snapshot().session.value());
    const std::string cube    = std::to_string(h.cube_id().value());
    auto run = [&h](const json& arguments) {
        const ToolActivity submitted = h.coordinator.submit({"object_add_shape", arguments.dump()}, "m-1");
        h.pump_to_completion(submitted.action_id);
        return std::make_pair(submitted, *h.coordinator.find(submitted.action_id));
    };
    const json hole{{"type", "negative_part"}, {"shape", "cylinder"}, {"center", {0, 0, 10}}, {"axis", {0, 0, 1}},
                    {"diameterMm", 5}, {"lengthMm", 20}};
    const json block{{"type", "part"}, {"shape", "box"}, {"center", {0, 15, 2}}, {"sizeMm", {10, 10, 4}}};

    // A region on the cube, so a new solid part has a link to break.
    h.workspace.set_analysis_for_testing(h.cube_id(), {});
    const ToolActivity marking = h.coordinator.submit({"object_mark_region", json{{"sessionId", session},
        {"regions", {{{"objectId", cube}, {"kind", "hidden"}, {"geometry", {{"type", "face"}, {"handle", "f1-0-0-0-0"}}}}}}}.dump()}, "m-0");
    h.pump_to_completion(marking.action_id);
    REQUIRE(h.coordinator.find(marking.action_id)->state == ToolState::Succeeded);
    std::vector<std::string> steps;
    const auto edits = h.workspace.subscribe_edits([&steps](const Workspace::WorkspaceEdit& edit) {
        if (edit.kind == Workspace::EditKind::Step)
            steps.push_back(edit.label);
    });

    // A hole takes nothing from the parts the regions are bound to.
    const std::uint64_t revision = h.workspace.snapshot().revision;
    const auto [hole_card, holed] = run(json{{"sessionId", session}, {"objectId", cube}, {"shapes", {hole}}});
    CHECK(hole_card.title.find("a negative part (5 x 20 mm cylinder)") != std::string::npos);
    REQUIRE(holed.state == ToolState::Succeeded);
    auto result = json::parse(holed.result_json);
    CHECK(registry.validate_output(*registry.find("object_add_shape"), result));
    CHECK(result["objectId"] == cube);
    CHECK(result["projectUndo"] == true);
    CHECK(result["parts"] == json::array({{{"partId", "1001"}, {"type", "negative_part"}, {"label", "5 x 20 mm cylinder"}}}));
    CHECK(result["regionsUnbound"] == json::array());
    CHECK(h.workspace.snapshot().revision > revision);
    CHECK(h.workspace.added_shapes.size() == 1);

    // Two shapes in one call are one undo step; the solid part unbinds the region.
    steps.clear();
    const auto [pair_card, paired] = run(json{{"sessionId", session}, {"objectId", cube}, {"shapes", {block, hole}}});
    CHECK(pair_card.title.find("a part (10 x 10 x 4 mm box); a negative part (5 x 20 mm cylinder)") != std::string::npos);
    REQUIRE(paired.state == ToolState::Succeeded);
    result = json::parse(paired.result_json);
    CHECK(registry.validate_output(*registry.find("object_add_shape"), result));
    CHECK(result["parts"].size() == 2);
    CHECK(result["parts"][0]["type"] == "part");
    CHECK(result["regionsUnbound"] == json::array({"r1"}));
    CHECK(steps == std::vector<std::string>{"Add primitive"});

    // Refused before anything is added: a hole that misses the object.
    const std::size_t shapes_before = h.workspace.added_shapes.size();
    json away = hole;
    away["center"] = {100, 0, 10};
    const auto [away_card, missed] = run(json{{"sessionId", session}, {"objectId", cube}, {"shapes", {block, away}}});
    REQUIRE(missed.state == ToolState::Failed);
    CHECK(missed.error->code == "invalid_arguments");
    CHECK(missed.error->message.find("is outside") != std::string::npos);
    CHECK(h.workspace.added_shapes.size() == shapes_before);
    json flat = block;
    flat["sizeMm"] = {10, 0, 4};
    CHECK(run(json{{"sessionId", session}, {"objectId", cube}, {"shapes", {flat}}}).second.error->code == "invalid_arguments");
    CHECK(run(json{{"sessionId", session}, {"objectId", "999"}, {"shapes", {block}}}).second.error->code == "not_found");

    json too_many = json::array();
    for (int index = 0; index < 17; ++index)
        too_many.push_back(block);
    json text = block;
    text["shape"] = "text";
    json box_with_axis = block;
    box_with_axis["axis"] = {0, 0, 1};
    json no_diameter = hole;
    no_diameter.erase("diameterMm");
    json modifier = block;
    modifier["type"] = "modifier";
    for (const json& bad : {json{{"sessionId", session}, {"objectId", cube}, {"shapes", json::array()}},
                            json{{"sessionId", session}, {"objectId", cube}, {"shapes", too_many}},
                            json{{"sessionId", session}, {"shapes", {block}}},
                            json{{"sessionId", session}, {"objectId", cube}, {"shapes", {text}}},
                            json{{"sessionId", session}, {"objectId", cube}, {"shapes", {box_with_axis}}},
                            json{{"sessionId", session}, {"objectId", cube}, {"shapes", {no_diameter}}},
                            json{{"sessionId", session}, {"objectId", cube}, {"shapes", {modifier}}},
                            json{{"sessionId", session}, {"objectId", cube}, {"shapes", {block}}, {"extra", 1}}})
        CHECK_FALSE(registry.validate_call(*registry.find("object_add_shape"), bad.dump()).valid());
}

TEST_CASE("the slice report checks supports, seams, the first layer and islands against the regions", "[tools][slicing][report][regions]")
{
    Harness h;
    FakeProductState store;
    h.coordinator.set_product_state(&store);
    const auto& registry = ToolRegistry::instance();
    const auto plate = h.workspace.snapshot().plates.at(0).id;
    Workspace::RegionRecord hole;
    hole.id   = "r1";
    hole.kind = "precision_hole";
    store.set_regions({hole});

    Workspace::SliceReport report;
    report.supports    = Workspace::SliceSupports{true, 40, {{h.cube_id(), "Cube", "r1", "region r1 (precision hole)", 12.345, 6, {1, 2, 3}},
                                                             {std::nullopt, "Cube", "", "hole of 5 mm", 3, 2, {0, 0, 0}}}, false};
    report.seams       = Workspace::SliceSeams{120, {{"r2", "hidden", "Cube", 118}}};
    report.first_layer = Workspace::SliceFirstLayer{0.2, {{h.cube_id(), "Cube", 400, true}}};
    report.islands     = Workspace::SliceIslands{{{h.cube_id(), "Cube", 12.4, 30, false, {5, 5, 12.4}}}, false};
    h.workspace.set_slice_report_for_testing(plate, report);
    h.workspace.set_plate_sliced(plate, true);

    const auto read = [&h](json arguments) {
        const std::string action = h.coordinator.submit({"slice_report", arguments.dump()}, "m-1").action_id;
        h.pump_to_completion(action);
        return json::parse(h.coordinator.find(action)->result_json);
    };
    const auto checked = read(json{{"sections", {"supports", "seams", "firstLayer", "islands"}}});
    CHECK(registry.validate_output(*registry.find("slice_report"), checked));
    CHECK_FALSE(checked.contains("summary"));
    CHECK(checked["supports"]["contacts"][0] == json{{"objectId", std::to_string(h.cube_id().value())}, {"object", "Cube"},
                                                     {"regionId", "r1"}, {"target", "region r1 (precision hole)"},
                                                     {"areaMm2", 12.35}, {"layers", 6}, {"at", {1, 2, 3}}});
    CHECK(checked["supports"]["contacts"][1]["objectId"] == "");
    CHECK(checked["seams"]["regions"][0]["seams"] == 118);
    CHECK(checked["firstLayer"]["objects"][0]["brim"] == true);
    CHECK(checked["islands"]["items"][0]["supported"] == false);
    // The regions went to the workspace with the request; a summary-only
    // read asks for no checks.
    CHECK(h.workspace.last_slice_request.regions.size() == 1);
    CHECK(h.workspace.last_slice_request.supports);
    const auto plain = read(json::object());
    CHECK_FALSE(plain.contains("supports"));
    CHECK_FALSE(h.workspace.last_slice_request.supports);
    CHECK(h.workspace.last_slice_request.regions.empty());
    CHECK_FALSE(registry.validate_call(*registry.find("slice_report"), R"({"sections":["supports","supports"]})").valid());
}

TEST_CASE("a settings patch survives model edits after its preview, but not a settings edit", "[tools][settings]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const auto preview = h.workspace.snapshot();
    const json patch{{"scope", "process"}, {"changes", {{"wall_loops", 4}}}, {"expectedSessionId", std::to_string(preview.session.value())},
                     {"expectedRevision", preview.revision}};
    // A copy is added after the preview; the patch still submits and applies.
    const ToolActivity copy = h.coordinator.submit(h.duplicate_cube_request(), "m-1");
    h.pump_to_completion(copy.action_id);
    REQUIRE(h.workspace.snapshot().revision > preview.revision);
    const ToolActivity applying = h.coordinator.submit({"settings_apply_patch", patch.dump()}, "m-2");
    h.pump_to_completion(applying.action_id);
    CHECK(h.coordinator.find(applying.action_id)->state == ToolState::Succeeded);

    // A settings edit after the preview is stale.
    const auto second = h.workspace.snapshot();
    const json again{{"scope", "process"}, {"changes", {{"wall_loops", 5}}}, {"expectedSessionId", std::to_string(second.session.value())},
                     {"expectedRevision", second.revision}};
    h.workspace.set_setting_for_testing("brim_width", "7");
    const std::uint64_t edited = h.workspace.snapshot().revision;
    const auto refusal = [&h](json arguments, const char* field, json value) {
        if (field != nullptr) arguments[field] = std::move(value);
        return *h.coordinator.submit({"settings_apply_patch", arguments.dump()}, "m-4").error;
    };
    CHECK(refusal(again, nullptr, {}).code == "stale_workspace");
    CHECK(refusal(again, nullptr, {}).message == "The settings changed at revision " + std::to_string(edited) +
                                                     ", after this patch was previewed at revision " + std::to_string(second.revision) +
                                                     ". Read and preview again.");
    CHECK(refusal(again, "expectedRevision", edited + 5).message ==
          "expectedRevision " + std::to_string(edited + 5) + " is newer than the project, which is at revision " + std::to_string(edited) +
              ". Give the revision settings_preview_patch returned.");
    CHECK(refusal(again, "expectedSessionId", "987654").message ==
          "The project this patch was previewed in is no longer open. Read the workspace and preview again.");

    // A refused call says what is wrong with it.
    const auto refused = registry.validate_call(*registry.find("settings_preview_patch"), json{{"scope", "process"}, {"changes", {{"wall_loops", 3}}}, {"intent", "x"}}.dump());
    REQUIRE_FALSE(refused.valid());
    CHECK(refused.error->message.find("intent is not a parameter of this tool") != std::string::npos);
    CHECK(registry.validate_call(*registry.find("settings_preview_patch"), "{}").error->message == "The call needs scope, changes.");
    const auto opening = registry.validate_call(*registry.find("project_open"), R"({"path":"C:/a.stl","unitConversion":"feet"})");
    CHECK(opening.error->message == R"(unitConversion is "feet"; it takes one of keep, inches.)");
    const auto both = registry.validate_call(*registry.find("project_open"), R"({"path":"C:/a.stl","new":true})");
    CHECK(both.error->message == "project_open takes exactly one of path and new.");
}

namespace {

Workspace::SliceFailure bed_refusal()
{
    Workspace::SliceFailure refusal;
    refusal.severity = "blocker";
    refusal.message  = "Plate 1: Cool Plate is not suggested for use printing filament 1 (Bambu PETG HF).";
    refusal.code     = "filament_not_match_bed_type";
    return refusal;
}

} // namespace

TEST_CASE("slice_start says whether OrcaSlicer began a run, had nothing to slice, or refused the plate", "[tools][slicing]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const auto plate = h.workspace.snapshot().plates.at(0).id;
    int calls = 0;
    const auto start = [&]() {
        const json arguments{{"plateId", std::to_string(plate.value())}};
        const std::string action = h.coordinator.submit({"slice_start", arguments.dump()}, "m-" + std::to_string(++calls)).action_id;
        h.pump_to_completion(action);
        return *h.coordinator.find(action);
    };

    SECTION("refused: nothing runs, and the reply carries OrcaSlicer's reason")
    {
        const Workspace::SliceFailure refusal = bed_refusal();
        h.workspace.refusal = refusal;
        for (int attempt = 0; attempt < 2; ++attempt) {
            const ToolActivity done = start();
            REQUIRE(done.state == ToolState::Succeeded);
            const json result = json::parse(done.result_json);
            CHECK(registry.validate_output(*registry.find("slice_start"), result));
            CHECK(result["started"] == false);
            CHECK(result["reason"] == json{{"kind", "refused"}, {"severity", "blocker"}, {"message", refusal.message}});
            CHECK_FALSE(result.contains("alreadySliced"));
            CHECK(result["slicing"]["running"] == false);
            CHECK(result["slicing"]["plates"][0]["sliced"] == false);
            CHECK(result["slicing"]["plates"][0]["sliceFailure"]["message"] == refusal.message);
        }
        CHECK(h.workspace.slice_starts == 2);
        // Asked again unchanged, OrcaSlicer refuses for the same reason: the
        // same failure, not a new one.
        CHECK(h.workspace.snapshot().plates.at(0).slice_failure->sequence == 1);

        // The slice_report of a plate refused says why it holds nothing.
        const std::string report = h.coordinator.submit({"slice_report", "{}"}, "m-report").action_id;
        h.pump_to_completion(report);
        const json read = json::parse(h.coordinator.find(report)->result_json);
        CHECK(registry.validate_output(*registry.find("slice_report"), read));
        CHECK(read["valid"] == false);
        CHECK(read["sliceFailure"] == json{{"kind", "refused"}, {"severity", "blocker"}, {"message", refusal.message},
                                           {"code", "filament_not_match_bed_type"}});

        // Once the plate is fixed a run begins, and the reason goes with it.
        h.workspace.refusal.reset();
        const ToolActivity began = start();
        CHECK(json::parse(began.result_json)["started"] == true);
        CHECK_FALSE(json::parse(began.result_json).contains("reason"));
        CHECK_FALSE(h.workspace.snapshot().plates.at(0).slice_failure);
    }

    SECTION("nothing to slice: the plate is sliced and unchanged")
    {
        h.workspace.set_plate_sliced(plate, true);
        const ToolActivity done = start();
        REQUIRE(done.state == ToolState::Succeeded);
        const json result = json::parse(done.result_json);
        CHECK(registry.validate_output(*registry.find("slice_start"), result));
        CHECK(result["started"] == false);
        CHECK(result["alreadySliced"] == true);
        CHECK_FALSE(result.contains("reason"));
        CHECK_FALSE(h.workspace.snapshot().slicing.running);
    }

    SECTION("a run began")
    {
        const ToolActivity done = start();
        REQUIRE(done.state == ToolState::Succeeded);
        const json result = json::parse(done.result_json);
        CHECK(result["started"] == true);
        CHECK(result["slicing"]["running"] == true);
        CHECK(result["slicing"]["handle"] == done.action_id);
        CHECK_FALSE(result.contains("reason"));
        CHECK_FALSE(result.contains("alreadySliced"));
        // The chat's model learns where the person watches the run and that
        // the app reports its end; an MCP client, that nothing reports it.
        CHECK(result["note"].get<std::string>().find("card in the chat") != std::string::npos);
        h.workspace.finish_slice_for_testing(false);
        const std::string mcp = h.coordinator
                                    .submit({"slice_start", json{{"plateId", std::to_string(plate.value())}}.dump()}, "mcp",
                                            {}, ToolSource::Mcp)
                                    .action_id;
        h.pump_to_completion(mcp);
        const json from_mcp = json::parse(h.coordinator.find(mcp)->result_json);
        REQUIRE(from_mcp["started"] == true);
        CHECK(from_mcp["note"].get<std::string>().find("Nothing notifies this client") != std::string::npos);
        CHECK(from_mcp["note"].get<std::string>().find("card") == std::string::npos);

        // In the next project the handle names nothing: action ids start
        // again there.
        h.workspace.finish_slice_for_testing(true);
        h.workspace.replace_project(one_plate_snapshot());
        h.workspace.refusal = bed_refusal();
        const ToolActivity refused = start();
        CHECK(json::parse(refused.result_json)["started"] == false);
        CHECK_FALSE(json::parse(refused.result_json)["slicing"].contains("handle"));
    }
}

TEST_CASE("neither read has an intent section", "[tools][inspect][report]")
{
    // The intent section returned setup_record's fields, and slice_report's
    // measured the slice against them; both went with the fields.
    const auto& registry = ToolRegistry::instance();
    CHECK_FALSE(registry.validate_call(*registry.find("workspace_inspect"), json{{"sections", {"intent"}}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(*registry.find("slice_report"), json{{"sections", {"summary", "intent"}}}.dump()).valid());
    CHECK(registry.validate_call(*registry.find("slice_report"), json{{"sections", {"summary", "islands"}}}.dump()).valid());
}

TEST_CASE("pictures, attachments, slice detail, cancels and exports", "[tools][outputs]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const auto  snapshot = h.workspace.snapshot();
    const std::string session = std::to_string(snapshot.session.value());
    const auto plate = snapshot.plates.at(0).id;
    auto run = [&h, &registry](const std::string& tool, const json& arguments) {
        const ToolActivity submitted = h.coordinator.submit({tool, arguments.dump()}, "m-1");
        h.pump_to_completion(submitted.action_id);
        const ToolActivity done = *h.coordinator.find(submitted.action_id);
        if (done.state == ToolState::Succeeded)
            CHECK(registry.validate_output(*registry.find(tool), json::parse(done.result_json)));
        return std::make_pair(submitted, done);
    };

    // A picture comes back beside its result.
    const auto [render_card, rendered] = run("view_render", json{{"view", "front"}, {"widthPx", 640}, {"heightPx", 480}});
    REQUIRE(rendered.image);
    CHECK(rendered.image->mime_type == "image/png");
    CHECK(rendered.image->base64 == "iVBORw0KGgo=");
    CHECK(json::parse(rendered.result_json)["view"] == "front");
    CHECK_FALSE(registry.validate_call(*registry.find("view_render"), R"({"view":"back"})").valid());
    CHECK_FALSE(registry.validate_call(*registry.find("view_render"), R"({"widthPx":4000})").valid());

    // Attachments: a picture as an image, text as text, a missing one refused.
    h.workspace.m_attachment_contents["Model Pictures/cover.png"] = {"Model Pictures/cover.png", "Model Pictures", "image/png", 9, "image", "cover", 2, 1, false};
    h.workspace.m_attachment_contents["Others/notes.txt"] = {"Others/notes.txt", "Others", "text/plain", 5, "text", "hello", 0, 0, false};
    const auto picture = run("project_attachment_read", json{{"id", "Model Pictures/cover.png"}}).second;
    REQUIRE(picture.image);
    CHECK(picture.image->base64 == "Y292ZXI=");
    CHECK(json::parse(picture.result_json)["widthPx"] == 2);
    const auto notes = run("project_attachment_read", json{{"id", "Others/notes.txt"}}).second;
    CHECK_FALSE(notes.image);
    CHECK(json::parse(notes.result_json)["text"] == "hello");
    CHECK(run("project_attachment_read", json{{"id", "../secret.txt"}}).second.error->code == "not_found");

    // Slice detail says when there is no slice, then pages the layers.
    CHECK(json::parse(run("slice_inspect", json{{"view", "layers"}}).second.result_json)["valid"] == false);
    h.workspace.set_plate_sliced(plate, true);
    const auto layers = json::parse(run("slice_inspect", json{{"view", "layers"}, {"count", 2}}).second.result_json);
    CHECK(layers["layerCount"] == 3);
    CHECK(layers["layers"].size() == 2);
    CHECK(layers["next"] == 2);
    CHECK(layers["layers"][1]["speedMmS"] == json{{"before", 20}, {"after", 60}});
    const auto gcode = json::parse(run("slice_inspect", json{{"view", "gcode"}}).second.result_json);
    CHECK(gcode["gcode"] == "G28\nG1 X10\nM104 S0\n");
    CHECK_FALSE(gcode.contains("next"));

    // A G-code file: an attached one or a print from the history. The host
    // finds it, and its path is never in the result.
    using FoundFile = ToolExecutionCoordinator::FoundFile;
    h.coordinator.set_gcode_file_resolver([](const std::string& attachment, const std::string& print) {
        if (attachment == "a-1") return FoundFile{"/files/attached.gcode", {}, {}};
        if (print == "0123abcd") return FoundFile{"/files/printed.gcode", {}, {}};
        return FoundFile{{}, "refused", "The project no longer keeps this G-code's file, so it can't be read."};
    });
    const auto differs = run("slice_inspect", json{{"view", "settings"}, {"gcode", "0123abcd"}}).second;
    CHECK(h.workspace.m_last_inspect.file == "/files/printed.gcode");
    const auto settings = json::parse(differs.result_json);
    CHECK(settings["settings"] == json::array({json{{"key", "wall_loops"}, {"file", "2"}, {"project", "4"}}}));
    CHECK(settings["longSettings"] == json::array({"machine_start_gcode"}));
    CHECK(settings["mainSettings"] == json::array({json{{"key", "layer_height"}, {"file", "0.2"}}}));
    CHECK_FALSE(settings.contains("plateId"));
    CHECK(differs.result_json.find("/files/") == std::string::npos);
    CHECK(json::parse(run("slice_inspect", json{{"view", "gcode"}, {"attachmentId", "a-1"}}).second.result_json)["gcode"] == "G28\n");
    CHECK(h.workspace.m_last_inspect.file == "/files/attached.gcode");
    const auto unreadable = json::parse(run("slice_inspect", json{{"view", "layers"}, {"attachmentId", "a-1"}}).second.result_json);
    CHECK(unreadable["valid"] == false);
    CHECK(unreadable["reason"] == "This file does not mark its layers in a way the app knows.");
    CHECK(run("slice_inspect", json{{"view", "settings"}, {"gcode", "ffffffff"}}).second.error->code == "refused");
    const auto takes = [&](const json& arguments) {
        return registry.validate_call(*registry.find("slice_inspect"), arguments.dump()).valid();
    };
    CHECK_FALSE(takes({{"view", "settings"}, {"gcode", "0123abcd"}, {"attachmentId", "a-1"}}));
    CHECK_FALSE(takes({{"view", "settings"}, {"gcode", "0123abcd"}, {"plateId", "1"}}));
    CHECK_FALSE(takes({{"view", "settings"}, {"gcode", "0123"}}));
    CHECK_FALSE(takes({{"view", "settings"}, {"attachmentId", ""}}));

    // A cancel needs no card and stops only what the tools started. An edit
    // invalidates the slice, so slicing again starts a run.
    h.workspace.set_plate_sliced(plate, false);
    const auto started = run("slice_start", json::object()).second;
    const std::string slice_handle = json::parse(started.result_json)["handle"];
    const auto [cancel_card, cancelled] = run("activity_cancel", json{{"handle", slice_handle}});
    CHECK(json::parse(cancelled.result_json)["kind"] == "slice");
    CHECK(json::parse(cancelled.result_json)["cancelled"] == true);
    CHECK_FALSE(h.workspace.snapshot().slicing.running);
    CHECK(json::parse(run("activity_cancel", json{{"handle", slice_handle}}).second.result_json)["cancelled"] == false);
    // A slice the person starts afterwards is not stopped by the old handle.
    REQUIRE(h.workspace.start_slice(std::nullopt, false).succeeded());
    CHECK(json::parse(run("activity_cancel", json{{"handle", slice_handle}}).second.result_json)["cancelled"] == false);
    CHECK(h.workspace.snapshot().slicing.running);
    h.workspace.finish_slice_for_testing(false);
    CHECK(run("activity_cancel", json{{"handle", "nothing"}}).second.error->code == "not_found");

    // An export never overwrites a file unless the call says to.
    const auto folder = unique_temp_path("export-test");
    std::filesystem::create_directories(folder);
    const std::string target = (folder / "plate.gcode").u8string();
    h.workspace.set_plate_sliced(plate, true);
    std::ofstream(std::filesystem::u8path(target)) << "old";
    const json exporting{{"sessionId", session}, {"kind", "gcode"}, {"path", target}};
    CHECK(h.coordinator.submit({"export_file", exporting.dump()}, "m-3").error->code == "invalid_arguments");
    json replacing = exporting;
    replacing["overwrite"] = true;
    const auto contents = [&target] {
        std::ifstream file(std::filesystem::u8path(target));
        return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    };
    h.workspace.m_details.license = "CC BY-NC-SA 4.0";
    const ToolActivity licensed = h.coordinator.submit({"export_file", replacing.dump()}, "m-5");
    CHECK(licensed.title.find("Export the G-code to " + target + ", replacing it") == 0);
    CHECK(licensed.title.find("the project's license is CC BY-NC-SA 4.0") != std::string::npos);
    h.pump_to_completion(licensed.action_id);
    const auto exported = json::parse(h.coordinator.find(licensed.action_id)->result_json);
    CHECK(registry.validate_output(*registry.find("export_file"), exported));
    CHECK(exported["licenseRestricted"] == true);
    CHECK(exported["files"] == json::array({target}));
    CHECK(contents() == "gcode");
    CHECK(exported["sliceWarnings"] == json::array());

    // The activity and result name what the slice itself says is wrong.
    Workspace::SliceReport warned;
    warned.valid    = true;
    warned.findings = {{"", "It seems object cube-a has floating cantilever.", false, "cube-a"},
                       {"10018003", "Traditional timelapse may mark the surface", false, "", "timelapse"}};
    warned.conflict = "Conflicts of G-code paths at Z = 4.20mm";
    h.workspace.set_slice_report_for_testing(plate, warned);
    const ToolActivity warning_card = h.coordinator.submit({"export_file", replacing.dump()}, "m-6");
    CHECK(warning_card.title.find("the slice has 2 warnings, first: It seems object cube-a has floating cantilever.") != std::string::npos);
    h.pump_to_completion(warning_card.action_id);
    const auto warned_result = json::parse(h.coordinator.find(warning_card.action_id)->result_json);
    CHECK(registry.validate_output(*registry.find("export_file"), warned_result));
    CHECK(warned_result["sliceWarnings"] == json::array({"It seems object cube-a has floating cantilever.", "Conflicts of G-code paths at Z = 4.20mm"}));
    CHECK(registry.find("export_file")->action_class == ActionClass::Destructive);
    CHECK_FALSE(registry.validate_call(*registry.find("export_file"), json{{"sessionId", session}, {"kind", "project_3mf"}, {"path", target}, {"plateId", "1"}}.dump()).valid());
    CHECK_FALSE(registry.validate_call(*registry.find("export_file"), json{{"sessionId", session}, {"kind", "gcode"}, {"path", target}, {"objectIds", {"1"}}}.dump()).valid());
    std::filesystem::remove_all(folder);
}

TEST_CASE("an export with no path waits for the Save window and ends with what the person chose there", "[tools][outputs]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const std::string session = std::to_string(h.workspace.snapshot().session.value());
    const auto plate = h.workspace.snapshot().plates.at(0).id;
    std::vector<std::pair<std::string, Workspace::ExportRequest>> asked;
    h.coordinator.set_export_place_chooser(
        [&asked](const std::string& action_id, const Workspace::ExportRequest& request) { asked.emplace_back(action_id, request); });
    const auto folder = unique_temp_path("export-place-test");
    std::filesystem::create_directories(folder);
    const std::string target = (folder / "plate.gcode").u8string();
    const json no_path{{"sessionId", session}, {"kind", "gcode"}};

    // A plate with no slice is refused before the window opens.
    h.workspace.set_plate_sliced(plate, false);
    const ToolActivity unsliced = h.coordinator.submit({"export_file", no_path.dump()}, "m-1");
    REQUIRE(unsliced.state == ToolState::Failed);
    CHECK(unsliced.error->code == "needs_step");
    CHECK(asked.empty());
    h.workspace.set_plate_sliced(plate, true);
    CHECK(registry.validate_call(*registry.find("export_file"), no_path.dump()).valid());

    // The call waits while the window is open, and its card names no place.
    const ToolActivity cancelled = h.coordinator.submit({"export_file", no_path.dump()}, "m-2");
    CHECK(cancelled.title == "Export the G-code");
    for (int tick = 0; tick < 20; ++tick)
        h.coordinator.pump();
    REQUIRE(asked.size() == 1);
    CHECK(asked[0].first == cancelled.action_id);
    CHECK(asked[0].second.kind == "gcode");
    CHECK(asked[0].second.path.empty());
    CHECK(h.coordinator.find(cancelled.action_id)->state == ToolState::Running);

    // Closing the window ends the call cancelled, nothing written, and the
    // model told so; a late answer changes nothing.
    REQUIRE(h.coordinator.export_chosen(cancelled.action_id, std::nullopt));
    const ToolActivity& closed = *h.coordinator.find(cancelled.action_id);
    REQUIRE(closed.state == ToolState::Cancelled);
    CHECK_FALSE(closed.error.has_value());
    const json closed_result = json::parse(closed.result_json);
    CHECK(closed_result["saved"] == false);
    CHECK(closed_result["message"].get<std::string>().find("Nothing was written") != std::string::npos);
    CHECK(h.workspace.exports == 0);
    Workspace::ExportRequest late = asked[0].second;
    late.path = target;
    CHECK_FALSE(h.coordinator.export_chosen(cancelled.action_id, late));
    CHECK_FALSE(std::filesystem::exists(std::filesystem::u8path(target)));

    // A place chosen in the window is written, and the card names it.
    const ToolActivity saved = h.coordinator.submit({"export_file", no_path.dump()}, "m-3");
    h.coordinator.pump();
    REQUIRE(asked.size() == 2);
    Workspace::ExportRequest chosen = asked[1].second;
    chosen.path = target;
    REQUIRE(h.coordinator.export_chosen(saved.action_id, chosen));
    const ToolActivity& written = *h.coordinator.find(saved.action_id);
    REQUIRE(written.state == ToolState::Succeeded);
    CHECK(written.title == "Export the G-code to " + target);
    const json written_result = json::parse(written.result_json);
    CHECK(registry.validate_output(*registry.find("export_file"), written_result));
    CHECK(written_result["files"] == json::array({target}));
    CHECK(h.workspace.exports == 1);

    // A path the person gave in the chat is written with no window.
    const std::string typed = (folder / "typed.gcode").u8string();
    const ToolActivity direct = h.coordinator.submit({"export_file", json{{"sessionId", session}, {"kind", "gcode"}, {"path", typed}}.dump()}, "m-4");
    h.pump_to_completion(direct.action_id);
    REQUIRE(h.coordinator.find(direct.action_id)->state == ToolState::Succeeded);
    CHECK(json::parse(h.coordinator.find(direct.action_id)->result_json)["files"] == json::array({typed}));
    CHECK(asked.size() == 2);
    CHECK(h.workspace.exports == 2);
    std::filesystem::remove_all(folder);
}

TEST_CASE("in the project chat a preset is saved by the person, from the card its preview proposes", "[tools][settings]")
{
    Harness h;
    h.coordinator.set_saves_need_approval(true);
    std::vector<std::string> saved;
    h.coordinator.set_proposal_saved([&saved](const ToolActivity& apply) { saved.push_back(apply.action_id); });
    const json patch{{"scope", "filament"}, {"target", {{"preset", "Fixture PLA"}}}, {"changes", {{"nozzle_temperature", "225"}}},
                     {"persistAs", "Fixture PLA · MK4 calibrated"}};
    const std::string preview_id = h.coordinator.submit({"settings_preview_patch", patch.dump()}, "m-1").action_id;
    h.coordinator.pump();
    const ToolActivity preview = *h.coordinator.find(preview_id);
    REQUIRE(preview.state == ToolState::Succeeded);
    REQUIRE_FALSE(preview.proposal_json.empty());
    // Board 5b's slots, from the preview and the setting's own label and unit.
    const json proposal = json::parse(preview.proposal_json);
    CHECK(proposal["title"] == "Save 225 °C as a new filament preset");
    CHECK(proposal["rows"] == json::array({json{{"icon", "save"}, {"text", "New preset · Fixture PLA · MK4 calibrated"}},
                                           json{{"icon", "thermometer"}, {"text", "Nozzle temperature 210 → 225 °C"}},
                                           json{{"icon", "info"}, {"text", "Fixture PLA itself is unchanged"}}}));
    CHECK(proposal["save"] == "Save preset");
    CHECK(proposal["other"] == "Pick another block");
    CHECK(proposal["receipt"] == "Filament preset · nozzle temperature 225 °C");
    // What Undo on its receipt takes back: a copy, made from Fixture PLA.
    CHECK(proposal["undo"] == json{{"base", "Fixture PLA"}, {"label", "Fixture PLA"}, {"newCopy", true}, {"restore", {{"nozzle_temperature", "210"}}}});

    // The Agent's own save is refused, and writes nothing.
    const auto snapshot = h.workspace.snapshot();
    json apply = patch;
    apply["expectedSessionId"] = std::to_string(snapshot.session.value());
    apply["expectedRevision"]  = snapshot.revision;
    const ToolActivity refused = h.coordinator.submit({"settings_apply_patch", apply.dump()}, "m-1");
    REQUIRE(refused.state == ToolState::Failed);
    CHECK(refused.error->code == "refused");
    CHECK(h.workspace.settings_for_testing().filaments.count("Fixture PLA · MK4 calibrated") == 0);

    // Save preset applies exactly what the preview showed, as the person's.
    CHECK(h.coordinator.approve_proposal(preview_id));
    const auto approved = std::find_if(h.coordinator.activities().begin(), h.coordinator.activities().end(),
                                       [&preview_id](const ToolActivity& item) { return item.approves == preview_id; });
    REQUIRE(approved != h.coordinator.activities().end());
    const std::string apply_id = approved->action_id;
    CHECK(approved->correlation_id == "m-1");
    h.pump_to_completion(apply_id);
    REQUIRE(h.coordinator.find(apply_id)->state == ToolState::Succeeded);
    CHECK(saved == std::vector<std::string>{apply_id});
    auto& fixture = h.workspace.settings_for_testing();
    REQUIRE(fixture.filaments.count("Fixture PLA · MK4 calibrated") == 1);
    CHECK(fixture.selected_filament == "Fixture PLA · MK4 calibrated");
    CHECK(fixture.filaments.at("Fixture PLA").saved.at("nozzle_temperature") == "210");
    // A second press saves nothing more; a proposal that is not open is a
    // broken page.
    CHECK_FALSE(h.coordinator.approve_proposal(preview_id));
    CHECK_THROWS_AS(h.coordinator.approve_proposal("nope"), std::logic_error);

    // A preview that saves nothing proposes nothing.
    json unsaved = patch;
    unsaved.erase("persistAs");
    const std::string plain = h.coordinator.submit({"settings_preview_patch", unsaved.dump()}, "m-2").action_id;
    h.coordinator.pump();
    CHECK(h.coordinator.find(plain)->proposal_json.empty());
}

TEST_CASE("a save the person approves goes stale with a settings change after its preview", "[tools][settings]")
{
    Harness h;
    h.coordinator.set_saves_need_approval(true);
    const json patch{{"scope", "filament"}, {"target", {{"preset", "Fixture PLA"}}}, {"changes", {{"nozzle_temperature", "225"}}},
                     {"persistAs", "Fixture PLA · MK4 calibrated"}};
    const std::string preview_id = h.coordinator.submit({"settings_preview_patch", patch.dump()}, "m-1").action_id;
    h.coordinator.pump();
    REQUIRE_FALSE(h.coordinator.find(preview_id)->proposal_json.empty());
    // The person edits a setting before pressing Save preset.
    const auto snapshot = h.workspace.snapshot();
    const json edit{{"scope", "process"}, {"changes", {{"wall_loops", 3}}}, {"expectedSessionId", std::to_string(snapshot.session.value())},
                    {"expectedRevision", snapshot.revision}};
    const std::string edited = h.coordinator.submit({"settings_apply_patch", edit.dump()}, "m-2", {}, ToolSource::Mcp).action_id;
    h.pump_to_completion(edited);
    REQUIRE(h.coordinator.find(edited)->state == ToolState::Succeeded);
    CHECK(h.coordinator.approve_proposal(preview_id));
    const auto approved = std::find_if(h.coordinator.activities().begin(), h.coordinator.activities().end(),
                                       [&preview_id](const ToolActivity& item) { return item.approves == preview_id; });
    REQUIRE(approved != h.coordinator.activities().end());
    CHECK(approved->state == ToolState::Failed);
    CHECK(approved->error->code == "stale_workspace");
    CHECK(h.workspace.settings_for_testing().filaments.count("Fixture PLA · MK4 calibrated") == 0);
}

TEST_CASE("a wrong plate id gets not_found from every tool that takes one", "[tools][errors]")
{
    Harness h;
    const std::string session = std::to_string(h.workspace.snapshot().session.value());
    const std::string export_path = unique_temp_path("no-plate", ".stl").u8string();
    const auto run = [&h](const char* tool, const json& arguments) {
        const std::string id = h.coordinator.submit({tool, arguments.dump()}, "m-1").action_id;
        h.pump_to_completion(id);
        return *h.coordinator.find(id);
    };
    for (const auto& [tool, arguments] : std::vector<std::pair<const char*, json>>{
             {"slice_start", {{"plateId", "999"}}},
             {"slice_report", {{"plateId", "999"}}},
             {"slice_inspect", {{"plateId", "999"}, {"view", "layers"}}},
             {"view_render", {{"plateId", "999"}}},
             {"export_file", {{"sessionId", session}, {"kind", "stl"}, {"path", export_path}, {"plateId", "999"}}}}) {
        INFO(tool);
        const ToolActivity activity = run(tool, arguments);
        REQUIRE(activity.state == ToolState::Failed);
        CHECK(activity.error->code == "not_found");
        CHECK(activity.error->message == "That plate is not in the open project. Read workspace_inspect for the plate ids.");
    }
}

TEST_CASE("a stale call names the project it expected and the project as it is", "[tools][errors]")
{
    Harness h;
    const auto added = h.workspace.duplicate_object(h.cube_id());
    REQUIRE(added.object_id);
    REQUIRE(h.workspace.remove_object(*added.object_id).succeeded());
    const auto snapshot = h.workspace.snapshot();
    const std::string id = h.coordinator.submit({"project_delete_items",
                                                 json{{"sessionId", std::to_string(snapshot.session.value())},
                                                      {"items", {{{"objectId", std::to_string(added.object_id->value())}}}}}
                                                     .dump()},
                                                "m-1")
                               .action_id;
    h.pump_to_completion(id);
    const ToolActivity& stale = *h.coordinator.find(id);
    REQUIRE(stale.state == ToolState::Failed);
    CHECK(stale.error->code == "stale_workspace");
    const json details = json::parse(stale.error->details_json);
    CHECK(details["expectedSessionId"] == std::to_string(snapshot.session.value()));
    CHECK(details["currentSessionId"] == std::to_string(snapshot.session.value()));
    CHECK(details["currentRevision"] == snapshot.revision);
}

TEST_CASE("a failure code is one ToolErrors lists", "[tools][errors]")
{
    Harness h;
    std::string code = "refused";
    h.coordinator.set_extension_preflight([&code](ToolHandler, ToolActivity&) { return ToolError{code, "Not here."}; });
    CHECK(h.coordinator.submit({"workspace_inspect", "{}"}, "m-1").error->code == "refused");
    // An unlisted code is a defect in the code that chose it, not a refusal.
    code = "made_up";
    CHECK_THROWS_AS(h.coordinator.submit({"workspace_inspect", "{}"}, "m-2"), std::logic_error);
    // Every listed code reaches the caller as it was chosen.
    for (const std::string_view listed : ToolErrors::kCodes) {
        code = std::string(listed);
        INFO(code);
        CHECK(h.coordinator.submit({"workspace_inspect", "{}"}, "m-" + code).error->code == code);
    }
    CHECK_FALSE(ToolErrors::registered("unavailable_operation"));
}

// print_dialog_open opens OrcaSlicer's own send dialog and reports nothing
// about a send: the person presses Send there.
TEST_CASE("the print dialog opens for a sliced plate or a recorded G-code, and never sends", "[tools][print]")
{
    Harness h;
    const auto& registry = ToolRegistry::instance();
    const auto  plate    = h.workspace.snapshot().plates.at(0).id;
    std::vector<ToolExecutionCoordinator::PrintDialogRequest> asked;
    ToolExecutionCoordinator::PrintDialogOutcome answer{{}, {}, "select_machine"};
    h.coordinator.set_print_dialog_opener([&](const ToolExecutionCoordinator::PrintDialogRequest& request) {
        asked.push_back(request);
        return answer;
    });
    const auto run = [&h](const std::string& arguments, const char* correlation) -> const ToolActivity& {
        const std::string action = h.coordinator.submit({"print_dialog_open", arguments}, correlation).action_id;
        h.pump_to_completion(action);
        return *h.coordinator.find(action);
    };

    // A plate with no valid slice: slice it first, and the host is not asked.
    const ToolActivity& unsliced = run("{}", "m-1");
    REQUIRE(unsliced.state == ToolState::Failed);
    CHECK(unsliced.error->code == "needs_step");
    CHECK(unsliced.error->message.find("slice_start") != std::string::npos);
    CHECK(asked.empty());

    // When the app said why the plate did not slice, the call passes it on.
    Workspace::SliceFailure failure;
    failure.severity = "blocker";
    failure.message  = "The cube is outside the plate.";
    failure.setting  = "printable_area";
    REQUIRE(h.workspace.start_slice(plate, false).succeeded());
    h.workspace.fail_slice_for_testing(failure);
    const ToolActivity& refused_slice = run("{}", "m-1b");
    REQUIRE(refused_slice.state == ToolState::Failed);
    CHECK(refused_slice.error->code == "needs_step");
    CHECK(refused_slice.error->message.find("The cube is outside the plate.") != std::string::npos);
    CHECK(json::parse(refused_slice.error->details_json)["setting"] == "printable_area");
    CHECK(asked.empty());

    // The active plate's slice, once it has one.
    h.workspace.set_plate_warnings_for_testing(plate, std::nullopt);
    const ToolActivity& opened = run("{}", "m-2");
    REQUIRE(opened.state == ToolState::Succeeded);
    const json result = json::parse(opened.result_json);
    CHECK(registry.validate_output(*registry.find("print_dialog_open"), result));
    CHECK(result["opened"] == true);
    CHECK(result["dialog"] == "select_machine");
    REQUIRE(asked.size() == 1);
    CHECK(asked[0].plate == plate);
    CHECK(asked[0].gcode.empty());

    // A recorded G-code needs no slice; the host decides whether its kept
    // file can go, and its refusal is the call's.
    answer = {"refused", "The project no longer keeps this G-code's file.", {}};
    const ToolActivity& refused = run(R"({"gcode":"a71f8c04"})", "m-3");
    REQUIRE(refused.state == ToolState::Failed);
    CHECK(refused.error->code == "refused");
    REQUIRE(asked.size() == 2);
    CHECK(asked[1].gcode == "a71f8c04");
    CHECK_FALSE(asked[1].plate.has_value());

    // Not both, and only hex digits.
    CHECK(h.coordinator.submit({"print_dialog_open", json{{"plateId", std::to_string(plate.value())}, {"gcode", "a71f8c04"}}.dump()}, "m-4")
              .error->code == "invalid_arguments");
    CHECK(h.coordinator.submit({"print_dialog_open", R"({"gcode":"A71F8C04"})"}, "m-5").error->code == "invalid_arguments");
    CHECK(h.coordinator.submit({"print_dialog_open", R"({"gcode":"a71f"})"}, "m-6").error->code == "invalid_arguments");
}
