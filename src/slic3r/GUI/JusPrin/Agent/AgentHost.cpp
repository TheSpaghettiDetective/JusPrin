#include "AgentHost.hpp"
#include "AgentProtocol.hpp"
#include "ToolRegistry.hpp"
#include "LocalModelSetup.hpp"
#include "ManufacturingHistory.hpp"
#include "ProviderAgent.hpp"
#include "ProviderCodec.hpp"
#include "ProviderProfile.hpp"
#include "ToolResults.hpp"
#include "ToolExecution.hpp"
#include "slic3r/GUI/JusPrin/Workspace/SettingsSupport.hpp"
#include "slic3r/GUI/JusPrin/Support/Base64.hpp"
#include "slic3r/GUI/JusPrin/Support/Files.hpp"
#include "slic3r/GUI/JusPrin/Support/IssueReport.hpp"
#include "libslic3r/Exception.hpp"
#include "slic3r/GUI/JusPrin/Mcp/McpCatalog.hpp"
#include "slic3r/GUI/JusPrin/Mcp/McpConfigFile.hpp"
#include "slic3r/GUI/JusPrin/Mcp/McpRuntime.hpp"
#include "libslic3r/format.hpp"

#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

// Last: they define the L marker.
#include "slic3r/GUI/JusPrin/Support/SaidBy.hpp"
#include "slic3r/GUI/JusPrin/Support/Translate.hpp"

namespace Slic3r::GUI::JusPrin::Agent {

namespace {

using nlohmann::json;

json conversation_list_json(const ProjectStateDocument& document)
{
    json result = json::array();
    // A chat nobody has named yet goes untitled: the page names it in the
    // person's language. The document keeps its English default.
    for (const ConversationInfo& info : document.conversations())
        result.push_back(json{{"id", info.id}, {"title", document.needs_conversation_title(info.id) ? "" : info.title},
                              {"createdAt", info.created_at},
                              {"updatedAt", info.updated_at}, {"preview", info.preview}});
    return result;
}
// The key a chat's requests carry: unique across projects, and new for a
// copied project's chats.
std::string chat_key(const ProjectStateDocument& document, const std::string& conversation_id)
{
    return document.project_id() + "/" + conversation_id;
}

using Workspace::SelectionStatus;
using Workspace::WorkspaceSnapshot;

const char* role_name(MessageRole role)
{
    return role == MessageRole::User ? "user" : role == MessageRole::Note ? "note" : "assistant";
}

const char* state_name(MessageState state)
{
    switch (state) {
    case MessageState::Complete: return "complete";
    case MessageState::Streaming: return "streaming";
    case MessageState::Failed: return "failed";
    case MessageState::Stopped: return "stopped";
    }
    return "complete";
}

const char* availability_name(AgentAvailability availability)
{
    return availability == AgentAvailability::Ready ? "ready" : "unavailable";
}

json error_json(const AgentError& error)
{
    return json{{"code", error.code}, {"message", error.message}, {"retryable", error.retryable}};
}

json message_json(const ConversationMessage& message)
{
    json result{{"id", message.id},
                {"role", role_name(message.role)},
                {"state", state_name(message.state)},
                {"text", message.text},
                {"attempt", message.attempt}};
    if (!message.client_message_id.empty())
        result["clientMessageId"] = message.client_message_id;
    if (!message.in_reply_to.empty())
        result["inReplyTo"] = message.in_reply_to;
    // The page times a turn from the person's message; a message from a
    // document written before the stamp was stored has none.
    if (!message.created_at.empty())
        result["createdAt"] = message.created_at;
    if (message.error)
        result["error"] = error_json(*message.error);
    if (!message.attachment_ids.empty())
        result["attachments"] = message.attachment_ids;
    if (message.returned)
        result["returned"] = true;
    if (!message.swatch.empty())
        result["swatch"] = message.swatch;
    if (!message.file_report.empty()) {
        result["fileReport"]     = json::parse(message.file_report, nullptr, false);
        result["fileReportCard"] = message.file_report_card;
    }
    if (!message.issue_context.empty())
        result["issueContext"] = json::parse(message.issue_context, nullptr, false);
    if (!message.receipt.empty())
        result["receipt"] = json::parse(message.receipt, nullptr, false);
    if (!message.failed_work.empty())
        result["failedWork"] = message.failed_work;
    if (message.shown_in_window)
        result["shownInWindow"] = true;
    return result;
}

// Where a calibration test was started or opened from, as the shell names
// it (ShellController): Home, or a project's name.
constexpr const char* kFromHome = "Home";

const char* action_class_name(ActionClass action_class)
{
    switch (action_class) {
    case ActionClass::ReadOnly: return "read_only";
    case ActionClass::Mutation: return "mutation";
    case ActionClass::Destructive: return "destructive";
    }
    return "read_only";
}

// A tool call's own stored JSON, or an empty object while it has none.
json parsed_or_object(const std::string& text)
{
    return text.empty() ? json::object() : json::parse(text);
}

json activity_json(const ToolActivity& activity)
{
    json result{{"actionId", activity.action_id},
                {"source", activity.source == ToolSource::Mcp ? "mcp" : "agent"},
                {"correlationId", activity.correlation_id},
                {"server", activity.server},
                {"tool", activity.tool},
                {"title", activity.shown_title.empty() ? activity.title : activity.shown_title},
                {"arguments", parsed_or_object(activity.arguments_json)},
                {"actionClass", action_class_name(activity.action_class)},
                {"sessionId", std::to_string(activity.session)},
                {"expectedRevision", activity.expected_revision},
                {"state", tool_state_name(activity.state)},
                {"progress", json{{"current", activity.progress_current}, {"total", activity.progress_total}}}};
    if (!activity.result_json.empty())
        result["result"] = parsed_or_object(activity.result_json);
    if (activity.error)
        result["error"] = json{{"code", activity.error->code}, {"message", activity.error->message},
                                {"details", json::parse(activity.error->details_json)}};
    if (!activity.proposal_json.empty())
        result["proposal"] = parsed_or_object(activity.proposal_json);
    if (!activity.approves.empty())
        result["approves"] = activity.approves;
    return result;
}

json gcode_marker_json(const GcodeRecord& record, const GcodeDestination& destination)
{
    const bool exported = destination.kind == GcodeDestination::Kind::Export;
    return json{{"id", destination.id},
                {"seq", destination.seq},
                {"kind", exported ? "export" : "send"},
                {"at", destination.at},
                {"conversationId", destination.conversation_id},
                {"afterId", destination.after_id},
                {"hash", record.hash},
                {"plateIndex", record.plate_index},
                {"plateName", record.plate_name},
                {"fileName", exported ? std::filesystem::u8path(destination.path).filename().u8string() : std::string()},
                {"printerName", exported ? std::string() : destination.printer_name}};
}

json change_json(const ChangeEntry& change)
{
    json result{{"seq", change.seq},
                {"createdAt", change.created_at},
                {"kind", change.kind},
                {"actor", change.actor},
                // A restore's label is one of the app's own English lines
                // (ProjectPersistence), a step's an undo step's name and a
                // setting's OrcaSlicer's label: each is shown in the person's
                // language where a catalog has it. A preset's is its name.
                {"label", change.kind == "preset" || change.label.empty() ? change.label : translated(change.label.c_str())},
                {"location", change.location},
                {"conversationId", change.conversation_id},
                {"afterId", change.after_id}};
    if (change.external) result["external"] = true;
    if (!change.client.empty()) result["client"] = change.client;
    if (change.kind == "setting") {
        result["from"]   = change.from;
        result["to"]     = change.to;
        result["preset"] = change.preset;
        if (!change.key.empty()) result["key"] = change.key;
    }
    return result;
}

// `live` is null for an entry no work in this session stands behind: one still
// marked running was cut off when its project was closed.
json work_json(const WorkEntry& work, const int* current, const int* total, const std::string* detail, bool cancellable)
{
    const bool live = current != nullptr;
    json result{{"seq", work.seq},
                {"id", work.id},
                {"startedAt", work.started_at},
                {"endedAt", work.ended_at},
                {"kind", work.kind},
                {"title", work.title},
                {"state", work.state == "running" && !live ? "interrupted" : work.state},
                {"detail", live && detail != nullptr && !detail->empty() ? *detail : work.detail},
                {"conversationId", work.conversation_id},
                {"afterId", work.after_id},
                {"cancellable", live && cancellable}};
    if (live)
        result["progress"] = json{{"current", *current}, {"total", *total}};
    return result;
}

// The most recent G-code records a request carries: enough to talk about the
// last few prints without the whole history.
constexpr std::size_t kGcodeHistoryInRequest = 10;

// --- Attachments ---------------------------------------------------------

// Byte caps: reject anything larger than the total cap; truncate text
// previews to keep state.json small.
constexpr std::size_t kMaxAttachmentBytes    = 32u * 1024u * 1024u;
constexpr std::size_t kTextPreviewChars      = 4000u;
constexpr std::size_t kAgentTextContextCap   = 256u * 1024u;
constexpr std::size_t kAgentBinaryContextCap = 10u * 1024u * 1024u;

std::string to_lower(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string extension_of(const std::string& name)
{
    const auto dot = name.find_last_of('.');
    if (dot == std::string::npos)
        return {};
    return to_lower(name.substr(dot + 1));
}

// Reduces a user-supplied name to one safe path component: basename only, no
// traversal, printable ASCII, length-capped. Never returns an empty string.
std::string sanitize_filename(const std::string& name)
{
    std::string base = name;
    const auto   slash = base.find_last_of("/\\");
    if (slash != std::string::npos)
        base = base.substr(slash + 1);
    std::string out;
    for (char c : base) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '.' || c == '-' || c == '_' || c == ' ')
            out += c;
        else
            out += '_';
    }
    std::size_t i = 0;
    while (i < out.size() && out[i] == '.') // no leading dots => no "." or ".."
        ++i;
    out = out.substr(i);
    if (out.empty())
        out = "file";
    if (out.size() > 128) // keep the extension tail, which is the informative end
        out = out.substr(out.size() - 128);
    return out;
}

const std::set<std::string>& text_extensions()
{
    static const std::set<std::string> v{
        "txt", "md",  "markdown", "csv", "tsv", "log",  "json", "yaml", "yml", "xml", "ini", "cfg",  "conf",
        "toml", "c",  "cc",       "cpp", "cxx", "h",    "hpp",  "hxx",  "py",  "js",  "mjs", "ts",   "tsx",
        "jsx",  "sh", "bash",     "zsh", "rs",  "go",   "java", "kt",   "cs",  "rb",  "php", "css",  "scss",
        "html", "htm", "sql",     "rst", "tex", "properties"};
    return v;
}

const std::set<std::string>& model_extensions()
{
    static const std::set<std::string> v{"stl", "obj",  "3mf",  "step", "stp", "amf",
                                         "oltp", "drc", "ply", "usd",  "usda", "usdc", "usdz", "abc"};
    return v;
}

bool is_valid_utf8(const std::string& s)
{
    std::size_t i = 0;
    const auto  n = s.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t         extra = 0;
        if (c < 0x80)
            extra = 0;
        else if ((c >> 5) == 0x6)
            extra = 1;
        else if ((c >> 4) == 0xE)
            extra = 2;
        else if ((c >> 3) == 0x1E)
            extra = 3;
        else
            return false;
        if (i + extra >= n && extra > 0)
            return false;
        for (std::size_t k = 1; k <= extra; ++k)
            if ((static_cast<unsigned char>(s[i + k]) >> 6) != 0x2)
                return false;
        i += extra + 1;
    }
    return true;
}

const char* image_mime_for(const std::string& ext)
{
    if (ext == "png")
        return "image/png";
    if (ext == "jpg" || ext == "jpeg")
        return "image/jpeg";
    if (ext == "gif")
        return "image/gif";
    if (ext == "webp")
        return "image/webp";
    return "application/octet-stream";
}

// The kind of picture an image's first bytes say it is, of the four the AI
// services take, or nothing. The extension can say otherwise: a phone photo
// renamed to .jpg, or a PNG saved as one.
const char* image_mime_in(const std::string& bytes)
{
    const auto at = [&bytes](std::size_t offset, const char* signature) {
        const std::size_t size = std::strlen(signature);
        return bytes.size() >= offset + size && bytes.compare(offset, size, signature) == 0;
    };
    if (at(0, "\x89PNG"))
        return "image/png";
    if (at(0, "\xFF\xD8\xFF"))
        return "image/jpeg";
    if (at(0, "GIF8"))
        return "image/gif";
    if (at(0, "RIFF") && at(8, "WEBP"))
        return "image/webp";
    return nullptr;
}

struct AttachmentClassification
{
    std::string kind;
    std::string mime;
};

// Maps a file name (and optional page-provided MIME) to the host's kind. Model
// and project files reach the Agent as native summaries, not decoded bytes.
AttachmentClassification classify_attachment(const std::string& name, const std::string& provided_mime)
{
    const std::string ext = extension_of(name);
    if (ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "gif" || ext == "webp")
        return {"image", image_mime_for(ext)};
    if (ext == "svg")
        return {"svg", "image/svg+xml"};
    if (ext == "pdf")
        return {"pdf", "application/pdf"};
    if (ext == "gcode" || ext == "g" || ext == "gco")
        return {"gcode", "text/x.gcode"};
    if (text_extensions().count(ext))
        return {"text", provided_mime.empty() ? "text/plain" : provided_mime};
    if (model_extensions().count(ext))
        return {"model", "model/3mf"};
    return {"unsupported", provided_mime};
}

// The saved, persisted fields of an attachment (no volatile image data URL).
json attachment_json(const AttachmentRecord& record)
{
    json result{{"id", record.id},
                {"name", record.original_name},
                {"kind", record.kind},
                {"mime", record.mime},
                {"sizeBytes", record.size_bytes},
                {"source", record.source},
                {"state", record.state}};
    if (!record.client_id.empty())
        result["clientId"] = record.client_id;
    if (!record.preview_text.empty())
        result["previewText"] = record.preview_text;
    if (!record.summary.empty())
        result["summary"] = record.summary;
    if (record.error)
        result["error"] = json{{"code", record.error->code}, {"message", record.error->message}};
    return result;
}

// Whether a picture of the active plate would show anything: the setup's
// count of printable objects where OrcaSlicer reports one, else any object on
// the active plate.
bool plate_has_printable_object(const WorkspaceSnapshot& snapshot)
{
    if (snapshot.applied_setup)
        return snapshot.applied_setup->printable_objects > 0;
    for (const Workspace::WorkspacePlate& plate : snapshot.plates)
        if (plate.active && !plate.objects.empty())
            return true;
    return false;
}

// A skill's name is its directory's (lowercase words joined by hyphens), its
// trigger one of Protocol::SkillTrigger (lowercase words joined by
// underscores); the page's skillParser.ts holds them to the same rules.
bool valid_skill_word_list(const std::string& value, char separator)
{
    if (value.empty() || value.size() > 64 || value.front() == separator || value.back() == separator)
        return false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        const bool word = (c >= 'a' && c <= 'z') || (separator == '-' && c >= '0' && c <= '9');
        if (!word && !(c == separator && value[i - 1] != separator))
            return false;
    }
    return true;
}

// A call that opened or imported a file and came back with OrcaSlicer's load
// report, whether the load succeeded or not: the model reads that report
// first in this call's result. A report of nothing (no file loaded, nothing
// OrcaSlicer said, as when the path does not exist) loaded no file.
bool brings_load_report(const ToolActivity& activity)
{
    const ToolDefinition* definition = ToolRegistry::instance().find(activity.tool);
    if (definition == nullptr || (definition->handler != ToolHandler::ProjectOpen &&
                                  definition->handler != ToolHandler::ObjectImport &&
                                  definition->handler != ToolHandler::ObjectImportFile))
        return false;
    json carrier = parsed_or_object(activity.result_json);
    if (!carrier.contains("report") && activity.error)
        carrier = parsed_or_object(activity.error->details_json);
    const json report = carrier.is_object() ? carrier.value("report", json::object()) : json::object();
    const json loads  = report.is_object() ? report.value("loads", json::array()) : json::array();
    const json items  = report.is_object() && report.contains("messages") && report["messages"].is_object() ?
                            report["messages"].value("items", json::array()) : json::array();
    return (loads.is_array() && !loads.empty()) || (items.is_array() && !items.empty());
}

bool has_handler(const std::string& tool, ToolHandler handler)
{
    const ToolDefinition* definition = ToolRegistry::instance().find(tool);
    return definition != nullptr && definition->handler == handler;
}

// A setup_record that recorded a purpose for the first time or changed it,
// as its own result says; the same purpose again, or a call that only
// changes the plan, is not.
bool purpose_changed(const ToolActivity& activity)
{
    if (!has_handler(activity.tool, ToolHandler::SetupRecord))
        return false;
    const std::string change = parsed_or_object(activity.result_json).value("purposeChange", "");
    return change == "first" || change == "changed";
}

// Whether a request's skills ask the model to check the setup against the
// purpose: the setup skill, or the file-loaded skill it gives way to.
bool asks_setup_check(const std::vector<AgentSkillUse>& skills)
{
    return std::any_of(skills.begin(), skills.end(), [](const AgentSkillUse& skill) {
        return skill.trigger == Protocol::SkillTrigger::kSetupChanged ||
               skill.trigger == Protocol::SkillTrigger::kFileLoaded;
    });
}

// The one sentence the host adds to the file-loaded skill, from state: when
// the conversation has no purpose recorded (no setup title).
// Fixed, so the same state always gives the same bytes.
constexpr const char* kNoPurposeSentence =
    "Nothing is recorded about what this print is for; once it is known, check the presets against it.";

// The workspace as the setup card and the model read it. What a chat holds
// (its setup title, its plan) is not the workspace's, and each reader adds
// what it needs: the card its own chat's title, headline and the plan's
// validity (card_context), the model the plan with a tool result. A chat
// checkpoint saves this alone, so a saved card reads them from its chat.
json context_json(const WorkspaceSnapshot& snapshot,
                  const std::optional<Workspace::ConfiguredPrinter>& configured = std::nullopt,
                  const json& printer_review = nullptr)
{
    json plates = json::array();
    for (const Workspace::WorkspacePlate& plate : snapshot.plates) {
        json objects = json::array();
        for (const Workspace::WorkspaceObject& object : plate.objects) {
            const bool selected = std::find(snapshot.selected_objects.begin(), snapshot.selected_objects.end(), object.id) !=
                                  snapshot.selected_objects.end();
            objects.push_back(json{{"id", std::to_string(object.id.value())},
                                   {"name", object.name},
                                   {"instances", object.instances.size()},
                                   {"selected", selected}});
        }
        // Absent, not zeroed, when the plate holds no slice: there is no
        // background slicing, so before Slice there is no honest number.
        json estimate = json(nullptr);
        if (plate.estimate)
            estimate = json{{"printTimeSeconds", plate.estimate->print_time_seconds},
                            {"materialGrams", plate.estimate->material_grams},
                            {"timeAvailable", plate.estimate->has_time || plate.estimate->print_time_seconds > 0},
                            {"materialAvailable", plate.estimate->has_material || plate.estimate->material_grams > 0},
                            {"materialCost", plate.estimate->has_cost ? json(plate.estimate->material_cost) : json(nullptr)}};
        const char* estimate_status = "current";
        if (plate.estimate_status == Workspace::EstimateStatus::Recomputing) estimate_status = "recomputing";
        else if (plate.estimate_status == Workspace::EstimateStatus::Stale)  estimate_status = "stale";
        json entry{{"id", std::to_string(plate.id.value())},
                   {"name", plate.name},
                   {"active", plate.active},
                   {"sliced", plate.sliced},
                   {"estimate", std::move(estimate)},
                   {"estimateStatus", estimate_status},
                   {"invalidatedBy", plate.invalidated_by},
                   {"objects", std::move(objects)}};
        if (plate.slice_failure)
            entry["sliceFailure"] = slice_failure_result(*plate.slice_failure);
        if (plate.slice_warnings)
            entry["sliceWarnings"] = slice_warnings_result(*plate.slice_warnings);
        // A calibration test's steps, while the plate's print holds them.
        if (plate.calibration)
            entry["calibration"] = calibration_steps_result(*plate.calibration);
        plates.push_back(std::move(entry));
    }

    json preset_deltas = json::array();
    for (const Workspace::PresetDelta& delta : snapshot.preset_deltas) {
        json entry{{"key", delta.key}, {"label", delta.label},
                   {"preset", delta.preset}, {"value", delta.value}};
        if (!delta.preset_type.empty()) entry["presetType"] = delta.preset_type;
        if (!delta.preset_name.empty()) entry["presetName"] = delta.preset_name;
        if (!delta.display.empty()) entry["display"] = delta.display;
        if (!delta.page.empty()) entry["page"] = delta.page;
        if (!delta.group.empty()) entry["group"] = delta.group;
        preset_deltas.push_back(std::move(entry));
    }

    const char* selection_status = "none";
    if (snapshot.selection_status == SelectionStatus::Objects)
        selection_status = "objects";
    else if (snapshot.selection_status == SelectionStatus::Unsupported)
        selection_status = "unsupported";
    json selected_ids = json::array();
    for (Workspace::ObjectId id : snapshot.selected_objects)
        selected_ids.push_back(std::to_string(id.value()));

    json applied_setup = nullptr;
    if (snapshot.applied_setup) {
        json locals = json::array();
        for (const Workspace::SetupLocalOverride& local : snapshot.applied_setup->local_overrides) {
            json entry{{"object", local.object}, {"target", local.target}, {"kind", local.kind},
                       {"key", local.key}, {"value", local.value}};
            if (!local.label.empty()) entry["label"] = local.label;
            if (!local.display.empty()) entry["display"] = local.display;
            locals.push_back(std::move(entry));
        }
        applied_setup = json{{"version", 1}, {"plateId", std::to_string(snapshot.applied_setup->plate.value())},
                             {"printableObjects", snapshot.applied_setup->printable_objects},
                             {"spiralMode", snapshot.applied_setup->spiral_mode},
                             {"variableLayerHeight", snapshot.applied_setup->variable_layer_height},
                             {"objects", snapshot.applied_setup->objects},
                             {"localOverrides", std::move(locals)}};
    }

    json setup_identity = nullptr;
    if (configured) {
        json filaments = json::array();
        for (const Workspace::ConfiguredFilament& filament : configured->filaments)
            filaments.push_back({{"preset", filament.preset}, {"material", filament.material}});
        setup_identity = json{{"printer", configured->preset}, {"nozzles", configured->nozzle_diameters},
                              {"plateType", configured->plate_type}, {"filaments", std::move(filaments)}};
    }

    return json{{"sessionId", std::to_string(snapshot.session.value())},
                {"revision", snapshot.revision},
                {"projectName", snapshot.setup.project_name},
                {"projectDirty", snapshot.setup.project_dirty},
                // "process" is the preset the setting deltas are measured
                // against; the other two describe the machine and slot 1's filament.
                {"printer", json{{"preset", snapshot.setup.printer_preset},
                                 {"filament", snapshot.setup.filament_preset},
                                 {"process", snapshot.setup.process_preset}}},
                {"plates", std::move(plates)},
                {"selection", json{{"status", selection_status}, {"objectIds", std::move(selected_ids)}}},
                {"history", json{{"canUndo", snapshot.can_undo}, {"canRedo", snapshot.can_redo}}},
                {"presetDeltas", std::move(preset_deltas)},
                {"appliedSetup", std::move(applied_setup)},
                {"setupIdentity", std::move(setup_identity)},
                {"printerReview", printer_review},
                {"currency", snapshot.currency}};
}

// The card's context: the workspace, under the setup title and the plan
// of the chat the card belongs to: its headline, and whether the project
// moved on since it was recorded and by what. A saved card reads its own
// chat's, never the active chat's; an inactive chat's plan cannot change.
json card_context(json context, const ProjectStateDocument& document, const std::string& conversation_id)
{
    const PlanRecord plan = document.plan(conversation_id);
    context["setupIntent"]       = document.setup_intent(conversation_id);
    context["planHeadline"]      = plan.headline;
    context["planValidity"]      = plan.validity;
    context["planInvalidatedBy"] = plan.invalidated_shown.empty() ? plan.invalidated_by : plan.invalidated_shown;
    if (const auto calibration = document.calibration())
        context["calibration"] = *calibration;
    return context;
}

json current_printer_review(Workspace::IWorkspace& workspace, IProductState& product_state)
{
    const auto configured = workspace.configured_printer();
    const auto devices = workspace.printers();
    const auto facts = product_state.has_printer_facts() ?
        product_state.printer_facts(printer_fact_key(configured, devices)) : std::vector<Workspace::PrinterFact>{};
    return printer_section_result(configured, devices, facts);
}

// What the person is told where an unexpected failure stopped their request,
// beside the report.
// Retryable: an outage or a passing failure lands here too, and a person
// should not have to type the message again.
AgentError unexpected_error() { return {"unexpected_error", translated(L("Something went wrong in JusPrin")), true}; }

} // namespace

Workspace::PrinterFactsStore* AgentHost::DocumentProductState::facts() const
{
    if (!m_facts && !m_facts_path.empty())
        m_facts = std::make_unique<Workspace::PrinterFactsStore>(Workspace::PrinterFactsStore::Config{m_facts_path, {}});
    return m_facts.get();
}

AgentHost::AgentHost(Workspace::IWorkspace& workspace,
                     ProjectPersistence&    persistence,
                     AgentAvailability      availability,
                     bool                   dark_appearance,
                     AgentServicePtr        agent,
                     AgentSetupServicePtr   setup)
    : m_workspace(workspace), m_persistence(persistence), m_product_state(persistence), m_tools(workspace),
      m_agent(std::move(agent)),
      m_setup(std::move(setup)), m_availability(availability), m_dark(dark_appearance)
{
    refresh_workspace_identity();
    m_workspace_subscription = m_workspace.subscribe([this](const Workspace::WorkspaceChanged& change) {
        m_last_session  = change.session.value();
        m_last_revision = change.revision;
        if (m_handshake)
            send_context();
    });
    m_tools.set_product_state(&m_product_state);
    m_tools.set_action_id_allocator([this]() { return m_persistence.document().allocate_action_id(); });
    using FoundFile = ToolExecutionCoordinator::FoundFile;
    // The file an attachment kept, or which of the three it is not: attached,
    // of this kind, kept.
    const auto attached_file = [this](const std::string& attachment_id, const std::string& kind, const std::string& not_attached) {
        const std::optional<AttachmentRecord> record = m_persistence.document().find_attachment(attachment_id);
        if (!record)
            return FoundFile{{}, "invalid_arguments", not_attached};
        const std::string name = "\"" + record->original_name + "\" (" + attachment_id + ")";
        if (record->kind != kind)
            return FoundFile{{}, "invalid_arguments", name + " is an attachment of kind " + record->kind + ", not " + kind + "."};
        if (record->stored_name.empty())
            return FoundFile{{}, "refused", "The app kept no file for " + name + " when it was attached" +
                                                (record->error ? ": " + record->error->message : ".")};
        return FoundFile{(std::filesystem::u8path(m_persistence.jusprin_data_dir()) / std::filesystem::u8path(record->relative_path()))
                             .u8string(), {}, {}};
    };
    m_tools.set_model_file_resolver([attached_file](const std::string& attachment_id) {
        return attached_file(attachment_id, "model",
                             "No model file attached in this chat has the id \"" + attachment_id +
                                 "\". Nothing was imported. Use an attachment id from the person's message; if they attached "
                                 "no model file, ask them to attach it.");
    });
    m_tools.set_gcode_file_resolver([this, attached_file](const std::string& attachment_id, const std::string& gcode) {
        if (gcode.empty())
            return attached_file(attachment_id, "gcode", "No G-code file attached in this chat has the id \"" + attachment_id +
                                                             "\". Use an attachment id from the person's message.");
        const NamedGcode named = gcode_named(m_persistence.document().gcode_records(), gcode);
        if (!named.record)
            return FoundFile{{}, named.error, named.message};
        const std::string copy = kept_gcode_copy(m_persistence.jusprin_data_dir(), named.record->hash);
        if (copy.empty())
            return FoundFile{{}, "refused", "The project no longer keeps this G-code's file, so it can't be read."};
        return FoundFile{copy, {}, {}};
    });
    m_tools.set_extension_executor([this](ToolHandler handler, const ToolActivity& activity) {
        // A session with a subject of its own answers for its own tools; the
        // host reads skills either way.
        if (m_session_tool_executor) {
            ToolExecutionCoordinator::ExtensionResult result = m_session_tool_executor(handler, activity);
            if (result.handled)
                return result;
        }
        if (handler == ToolHandler::SkillRead)
            return read_skill(activity);
        if (handler == ToolHandler::IssueReportOpen)
            return open_issue(activity);
        return ToolExecutionCoordinator::ExtensionResult{};
    });
    m_tools.set_agent_project_opened(
        [this](const Workspace::LoadReport& report) { m_agent_opened_reports.push_back(report); });
    m_tools.set_calibration_project(
        {[this] { return m_persistence.document().calibration().has_value(); },
         [this](const CalibrationHandover& handover, bool) { open_calibration_chat(handover, /*start=*/false); },
         [this](const std::function<void()>& generate) { m_persistence.continuing_project(generate); },
         [this](bool made, bool by_agent) { on_calibration_finished(made, by_agent); }});
    m_tools.set_saves_need_approval(true);
    m_tools.set_proposal_saved([this](const ToolActivity& apply) { m_saved_proposals.push_back(apply.action_id); });
    m_tools.set_slice_ended([this](const std::string& action_id) { m_ended_slices.push_back(action_id); });
    m_tool_activity_subscription = m_tools.subscribe([this](const ToolActivity& activity) {
        // A client that calls the app's tools is connected, however it was set up.
        if (activity.source == ToolSource::Mcp && m_mcp_connect.connected)
            m_mcp_connect.connected();
        if (m_step_listener && tool_state_terminal(activity.state))
            m_step_listener("tool", activity.tool + " " + tool_state_name(activity.state));
        // A failed call, the in-app Agent's or an MCP client's, leaves a line
        // in the app log; the chat shows it only to the person who opens it.
        if (activity.state == ToolState::Failed && activity.error)
            BOOST_LOG_TRIVIAL(warning) << "JusPrin tool call failed: " << activity.tool << " ("
                                       << (activity.source == ToolSource::Mcp ? "mcp" : "agent") << ", "
                                       << activity.action_id << "): " << activity.error->code << ": "
                                       << activity.error->message;
        if (activity.state == ToolState::Failed && activity.error && m_unexpected_error_handler &&
            (activity.error->code == "failed" || activity.error->code == "local_save_failed"))
            m_unexpected_error_handler("running the tool " + activity.tool,
                                       std::make_exception_ptr(ToolCallFailure(activity.error->code + ": " + activity.error->message)));
        // The last word of an action that replaced the project belongs to the
        // project it closed, not to the one now open.
        if (activity.session != m_workspace.snapshot().session.value())
            return;
        m_persistence.document().upsert_activity(activity, m_persistence.timestamp());
        if (m_handshake)
            send_tool_activity(activity);
        // setup_record writes the chat's setup title and plan headline, which
        // the card shows, and changes nothing in the workspace, so no
        // workspace change pushes them. One written on a chat you are not
        // looking at changes nothing on screen.
        if (m_handshake && activity.state == ToolState::Succeeded && has_handler(activity.tool, ToolHandler::SetupRecord)) {
            const ProjectStateDocument& document = m_persistence.document();
            if (document.conversation_of_message(activity.correlation_id) == document.active_conversation_id())
                send_context();
        }
        if (tool_state_terminal(activity.state))
            continue_after_tool(activity);
    });
    m_persistence.set_document_replaced_listener([this]() { on_document_replaced(); });
    m_persistence.set_change_listener([this](const ChangeEntry& change) {
        if (m_handshake)
            send_envelope(Protocol::kChangeAdded, json{{"change", change_json(change)}}.dump());
    });
}

AgentHost::~AgentHost()
{
    m_mcp.reset();
    if (m_agent)
        m_agent->cancel();
    // The persistence object outlives this host (the shell controller owns
    // both); drop the callbacks that capture `this`.
    m_persistence.set_document_replaced_listener({});
    m_persistence.set_change_listener({});
}

void AgentHost::start_mcp(const std::string& discovery_path)
{
    m_mcp_discovery_path = discovery_path;
    if (!m_mcp) {
        Mcp::ServerOptions options;
        options.port = Mcp::kPreferredPort;
        options.fallback_to_ephemeral = true;
        options.unexpected = [this](const std::string& doing, std::exception_ptr error) {
            if (!m_unexpected_error_handler)
                std::rethrow_exception(error);
            m_unexpected_error_handler(doing, error);
        };
        m_mcp = std::make_unique<Mcp::McpRuntime>(m_workspace, m_tools, std::filesystem::u8path(discovery_path), options);
    }
}

void AgentHost::set_send(SendFn send)
{
    m_send = std::move(send);
}

void AgentHost::reset_page()
{
    m_handshake = false;
}

void AgentHost::refresh_workspace_identity() const
{
    const WorkspaceSnapshot snapshot = m_workspace.snapshot();
    m_last_session  = snapshot.session.value();
    m_last_revision = snapshot.revision;
}

std::vector<ConversationMessage> AgentHost::conversation() const
{
    return m_persistence.document().messages(m_persistence.document().active_conversation_id());
}

void AgentHost::on_document_replaced()
{
    m_chat_transition_blocked = false;
    m_title.reset();
    if (m_mcp) m_mcp->detach_calls();
    if (m_agent)
        m_agent->cancel();
    m_stream.reset();
    m_queued_user_message_ids.clear();
    m_tool_continuations.clear();
    m_tools.clear();
    // Work that was running belongs to the project that was closed.
    m_live_work.clear();
    m_check_reopened_test = true;
    if (m_handshake)
        send_state();
}

void AgentHost::send_envelope(const char* type, const std::string& payload_json, const std::string& correlation_id)
{
    if (!m_send)
        return;
    // A live turn can finish while the person reads history. Its incremental
    // message and action events belong to the active chat, never the viewed
    // transcript; refresh the selected view from authoritative state instead.
    const std::string_view event_type(type);
    if (m_persistence.document().viewed_conversation_id() != m_persistence.document().active_conversation_id() &&
        (event_type == Protocol::kMessageAdded || event_type == Protocol::kAssistantStarted ||
         event_type == Protocol::kAssistantDelta || event_type == Protocol::kAssistantCompleted ||
         event_type == Protocol::kAssistantFailed || event_type == Protocol::kAssistantStopped ||
         event_type == Protocol::kToolActivity)) {
        send_state();
        return;
    }
    json envelope{{"protocol", Protocol::kName},
                  {"version", Protocol::kVersion},
                  {"id", "h-" + std::to_string(m_next_envelope_id++)},
                  {"type", type},
                  {"sessionId", std::to_string(m_last_session)},
                  {"revision", m_last_revision},
                  {"payload", json::parse(payload_json)}};
    if (!correlation_id.empty())
        envelope["correlationId"] = correlation_id;
    ++m_messages_sent;
    // ensure_ascii so the transport may embed the envelope directly in a
    // JavaScript source string without UTF-8 or line-separator hazards.
    m_send(envelope.dump(-1, ' ', true));
}

json AgentHost::told(const char* type, const AgentError& error) const
{
    BOOST_LOG_TRIVIAL(warning) << "JusPrin AI page is told " << type << " " << error.code << ": " << error.message
                               << (error.said.empty() ? std::string() : " (" + error.said + ")");
    return error_json(error);
}

void AgentHost::send_bridge_error(const std::string& code, const std::string& message, const std::string& correlation_id)
{
    told(Protocol::kBridgeError, AgentError{code, message});
    send_envelope(Protocol::kBridgeError, json{{"code", code}, {"message", message}}.dump(), correlation_id);
}

void AgentHost::send_state(const std::string& correlation_id)
{
    const WorkspaceSnapshot snapshot = m_workspace.snapshot();
    m_last_session  = snapshot.session.value();
    m_last_revision = snapshot.revision;

    const ProjectStateDocument& document = m_persistence.document();
    const std::string active = document.active_conversation_id();
    const std::string viewed = document.viewed_conversation_id();

    json conversations = conversation_list_json(document);

    json conversation = json::array();
    for (const ConversationMessage& message : document.messages(viewed))
        conversation.push_back(message_json(message));

    json resume{{"status", "active"}};
    if (viewed != active) {
        resume["status"] = "unavailable";
        if (const auto checkpoint = document.chat_checkpoint(viewed)) {
            const std::string version = checkpoint->value("versionId", "");
            resume["summary"] = card_context((*checkpoint)["summary"], document, viewed);
            resume["savedAt"] = checkpoint->value("savedAt", "");
            if (m_chat_version_exists && m_chat_version_exists(version)) {
                // The chat's intent and plan never left it; only the model
                // version can have moved on.
                const bool same_model = m_current_chat_version && m_current_chat_version() == version;
                resume["status"] = same_model ? "unchanged" : "changed";
                resume["versionId"] = version;
            }
        }
    }

    // Stored history first, overlaid by live coordinator records (the live
    // record is fresher while an action runs). The project_open that closed
    // the last project is still live while it finishes; it is not this
    // project's.
    std::vector<ToolActivity> merged = document.activities();
    const std::uint64_t session = m_workspace.snapshot().session.value();
    for (const ToolActivity& live : m_tools.activities()) {
        if (live.session != session)
            continue;
        const auto existing = std::find_if(merged.begin(), merged.end(),
                                           [&live](const ToolActivity& a) { return a.action_id == live.action_id; });
        if (existing == merged.end())
            merged.push_back(live);
        else
            *existing = live;
    }
    json tool_activities = json::array();
    for (const ToolActivity& activity : merged) {
        json entry = activity_json(activity);
        // A proposal saves through its live preview, which a reopen or a
        // restart leaves behind: its card says it was not saved.
        if (entry.contains("proposal") && m_tools.find(activity.action_id) == nullptr)
            entry["proposal"]["closed"] = true;
        tool_activities.push_back(std::move(entry));
    }

    json attachments = json::array();
    for (const AttachmentRecord& record : document.attachments()) {
        json entry = attachment_json(record);
        const std::string preview = attachment_preview_data_url(record);
        if (!preview.empty())
            entry["previewDataUrl"] = preview;
        attachments.push_back(std::move(entry));
    }

    // One line in the chat per time a G-code left the project.
    json gcode_markers = json::array();
    for (const GcodeRecord& record : document.gcode_records())
        for (const GcodeDestination& destination : record.destinations)
            gcode_markers.push_back(gcode_marker_json(record, destination));
    json changes = json::array();
    for (const ChangeEntry& change : document.changes())
        changes.push_back(change_json(change));
    json work = json::array();
    for (const WorkEntry& entry : document.work()) {
        const auto live = entry.state == "running" ? m_live_work.find(entry.id) : m_live_work.end();
        work.push_back(live == m_live_work.end() ? work_json(entry, nullptr, nullptr, nullptr, false) :
                                                   work_json(entry, &live->second.current, &live->second.total, &live->second.detail,
                                                             live->second.cancellable));
    }

    json payload{{"agent", json{{"status", availability_name(m_availability)}}},
                 {"appearance", m_dark ? "dark" : "light"},
                 {"conversations", std::move(conversations)},
                 {"activeConversationId", active},
                 {"viewedConversationId", viewed},
                 {"docRevision", document.doc_revision()},
                 {"chatResume", std::move(resume)},
                 {"projectChatBlocked", m_chat_transition_blocked},
                 {"conversation", std::move(conversation)},
                 {"streamingMessageId", m_stream && m_stream->conversation_id == viewed ? json(m_stream->message.id) : json(nullptr)},
                 {"conversationBusy", transition_busy()},
                 {"toolActivities", std::move(tool_activities)},
                 {"draft", m_persistence.draft()},
                 {"attachments", std::move(attachments)},
                 {"gcodeMarkers", std::move(gcode_markers)},
                 {"changes", std::move(changes)},
                 {"work", std::move(work)},
                 {"context", card_context(context_json(snapshot, m_workspace.configured_printer(),
                                                       current_printer_review(m_workspace, m_product_state)),
                                          document, active)}};
    if (m_model_source)
        payload["chatModel"] = chat_model_json(active);
    if (m_session_state_provider)
        payload["session"] = m_session_state_provider();
    if (m_navigation_state_provider)
        payload["navigation"] = m_navigation_state_provider();
    if (m_restore_points_provider)
        payload["restorePoints"] = m_restore_points_provider();
    send_envelope(Protocol::kState, payload.dump(), correlation_id);
}

void AgentHost::send_context()
{
    const WorkspaceSnapshot snapshot = m_workspace.snapshot();
    m_last_session  = snapshot.session.value();
    m_last_revision = snapshot.revision;
    const ProjectStateDocument& document = m_persistence.document();
    send_envelope(Protocol::kContext,
                  json{{"context", card_context(context_json(snapshot, m_workspace.configured_printer(),
                                                             current_printer_review(m_workspace, m_product_state)),
                                                document, document.active_conversation_id())}}
                      .dump());
}

void AgentHost::send_conversations()
{
    remember_chat_titles();
    send_envelope(Protocol::kConversationsUpdated,
                  json{{"conversations", conversation_list_json(m_persistence.document())},
                       {"busy", m_stream.has_value() || !m_tool_continuations.empty()}}.dump());
}

void AgentHost::on_page_message(const std::string& envelope_json)
{
    ++m_messages_received;

    // The page and this host ship in the same build, so an envelope that will
    // not parse, or a payload missing a field the page is required to send,
    // cannot happen unless the page is broken. A user can do nothing with such
    // a report. Reading strictly below lets nlohmann name the missing key or
    // the wrong type, and the fault travels on to GUI_App's handler, which
    // logs it and reports it once.
    //
    // Catching here buys the one thing that handler cannot see - which message
    // carried the fault - and then hands the fault straight back.
    std::string type;
    std::string envelope_id;
    try {
        dispatch_page_message(envelope_json, type, envelope_id);
    } catch (const json::exception& error) {
        throw RuntimeError("jusprin-agent-bridge: " + (type.empty() ? std::string("envelope") : type) + " " +
                           (envelope_id.empty() ? std::string("(no id)") : envelope_id) + ": " + error.what());
    }
}

void AgentHost::dispatch_page_message(const std::string& envelope_json, std::string& type, std::string& envelope_id)
{
    const json envelope = json::parse(envelope_json);
    // Not a check on our own build but a filter: anything else able to reach
    // this handler is not speaking our protocol, and its messages are not ours
    // to read. Answering rather than throwing keeps that a normal outcome.
    if (envelope.value("protocol", "") != Protocol::kName) {
        send_bridge_error("wrong_protocol", "The envelope does not carry the jusprin-agent-bridge protocol name.");
        return;
    }
    type        = envelope.at("type").get<std::string>();
    envelope_id = envelope.at("id").get<std::string>();
    if (m_step_listener)
        m_step_listener("page", type);
    const std::string payload = envelope.contains("payload") ? envelope["payload"].dump() : std::string("{}");

    if (type == Protocol::kHello) {
        handle_hello(envelope_id, payload);
        return;
    }

    // The handshake above negotiates the version, and both sides of it ship
    // together, so a mismatch here is a broken page rather than an old one.
    const int version = envelope.at("version").get<int>();
    if (version != Protocol::kVersion)
        throw RuntimeError("jusprin-agent-bridge: envelope version " + std::to_string(version) +
                           " does not match the negotiated protocol version " + std::to_string(Protocol::kVersion));
    if (!m_handshake) {
        send_bridge_error("handshake_required", "A hello handshake is required before other messages.", envelope_id);
        return;
    }

    if (type == Protocol::kStateRequest)
        send_state(envelope_id);
    else if (type == Protocol::kUserMessage)
        handle_user_message(envelope_id, payload);
    else if (type == Protocol::kStopGeneration)
        handle_stop(payload);
    else if (type == Protocol::kRetryMessage)
        handle_retry(envelope_id, payload);
    else if (type == Protocol::kToolCancel)
        handle_tool_cancel(envelope_id, payload);
    else if (type == Protocol::kSaveProposal)
        handle_save_proposal(envelope_id, payload);
    else if (type == Protocol::kUndoReceipt)
        handle_undo_receipt(envelope_id, payload);
    else if (type == Protocol::kWorkCancel)
        handle_work_cancel(envelope_id, payload);
    else if (type == Protocol::kCreateConversation)
        handle_create_conversation(envelope_id, payload);
    else if (type == Protocol::kSwitchConversation)
        handle_switch_conversation(envelope_id, payload);
    else if (type == Protocol::kRestoreConversation)
        handle_restore_conversation(envelope_id, payload);
    else if (type == Protocol::kRenameConversation)
        handle_rename_conversation(envelope_id, payload);
    else if (type == Protocol::kDeleteConversation)
        handle_delete_conversation(envelope_id, payload);
    else if (type == Protocol::kDraftUpdate)
        handle_draft_update(payload);
    else if (type == Protocol::kAttachFile)
        handle_attach_file(envelope_id, payload);
    else if (type == Protocol::kRemoveAttachment)
        handle_remove_attachment(envelope_id, payload);
    else if (type == Protocol::kSetupCheckKey)
        handle_setup_check_key(envelope_id, payload);
    else if (type == Protocol::kSetupCancel)
        handle_setup_cancel();
    else if (type == Protocol::kSetupRemoveKey)
        handle_setup_remove_key(envelope_id, payload);
    else if (type == Protocol::kLocalFind)
        handle_local_find(envelope_id, payload);
    else if (type == Protocol::kLocalCheck)
        handle_local_check(envelope_id, payload);
    else if (type == Protocol::kLocalCancel)
        handle_local_cancel();
    else if (type == Protocol::kLocalRemove)
        handle_local_remove(envelope_id);
    else if (type == Protocol::kAccountSignIn)
        handle_account_sign_in(envelope_id, false);
    else if (type == Protocol::kAccountCheck)
        handle_account_sign_in(envelope_id, true);
    else if (type == Protocol::kAccountCancel)
        handle_account_cancel();
    else if (type == Protocol::kAccountEmail)
        handle_account_email(envelope_id, payload);
    else if (type == Protocol::kAccountSendCode || type == Protocol::kAccountCode || type == Protocol::kAccountPassword)
        handle_account_email_step(type, payload);
    else if (type == Protocol::kAccountReopen || type == Protocol::kAccountOpenLink)
        handle_account_open_link(type, payload);
    else if (type == Protocol::kMcpCatalog)
        handle_mcp_catalog(envelope_id);
    else if (type == Protocol::kSettingsCatalogRequest)
        handle_settings_catalog(envelope_id);
    else if (type == Protocol::kSettingsAction)
        handle_settings_action(envelope_id, payload);
    else if (type == Protocol::kMcpPreview)
        handle_mcp_preview(envelope_id, payload);
    else if (type == Protocol::kMcpConnect)
        handle_mcp_connect(envelope_id, payload);
    else if (type == Protocol::kRevealPath)
        handle_reveal_path(envelope_id, payload);
    else if (type == Protocol::kPickAttachment)
        handle_pick_attachment(envelope_id, payload);
    else if (type == Protocol::kAttachDroppedFile)
        handle_attach_dropped_file(envelope_id, payload);
    else if (type == Protocol::kRefreshAccount)
        refresh_account();
    else if (type == Protocol::kRefreshAccountBox)
        request_account_box();
    else if (type == Protocol::kDeleteAccount)
        handle_delete_account(envelope_id);
    else if (type == Protocol::kSetChatModel)
        handle_set_chat_model(envelope_id, payload);
    else if (type == Protocol::kSkills)
        handle_skills(envelope_id, payload);
    else if (type == Protocol::kReportError) {
        if (!m_page_error_handler)
            throw std::logic_error("A page sent report_error to a host no web view shows");
        const json report = json::parse(payload);
        const json& event = report.at("event");
        if (!event.is_object())
            throw std::invalid_argument("A page's report_error carries no Sentry event");
        m_page_error_handler(report.at("error").get<std::string>(), report.at("where").get<std::string>(), event.dump());
    }
    else if (type == Protocol::kProjectInstructions) {
        // The project assistant's whole prompt, written by the page
        // (projectInstructions.ts) and kept in the project session's profile;
        // the app has no text of its own to fall back on. A session with
        // tools of its own (the printer panel) keeps the instructions it has.
        constexpr std::size_t kProjectInstructionsLimit = 32 * 1024;
        const json parsed = json::parse(payload, nullptr, false);
        const std::string text = parsed.is_object() ? parsed.value("text", std::string()) : std::string();
        // The page's own file, so a missing or oversized one is a broken page.
        if (text.empty() || text.size() > kProjectInstructionsLimit)
            throw RuntimeError("jusprin-agent-bridge: project_instructions carries " +
                               (text.empty() ? std::string("no text") : std::to_string(text.size()) + " bytes, over the limit"));
        if (m_session_profile.tool_names.empty()) {
            m_session_profile.instructions                    = text;
            m_session_profile.instructions_without_web_search = parsed.value("withoutWebSearch", std::string());
            // A turn the app started before the page had sent them waited
            // in the queue; see begin_reply.
            start_next_queued_reply();
        }
    }
    else if (!(m_page_message_handler && m_page_message_handler(type, json::parse(payload, nullptr, false))))
        throw RuntimeError("jusprin-agent-bridge: the message type \"" + type + "\" is not part of this protocol version");
}

void AgentHost::handle_skills(const std::string& envelope_id, const std::string& payload_json)
{
    // Every skill in one message, sorted by name. A skill has a trigger, a
    // description or both, and at most one has each trigger: the host fires
    // a skill by the event its trigger names, and the model reads a
    // described one by name. A payload that breaks a rule is refused whole
    // and the skills received before stay in force.
    constexpr std::size_t kSkillTextLimit        = 16 * 1024;
    constexpr std::size_t kSkillDescriptionLimit = 300;
    constexpr std::size_t kSkillsPayloadLimit    = 256 * 1024;
    const json parsed = payload_json.size() <= kSkillsPayloadLimit ? json::parse(payload_json, nullptr, false) : json();
    bool valid = parsed.is_object() && parsed.size() == 1 && parsed.contains("skills") && parsed["skills"].is_array();
    std::vector<AgentSkill> received;
    std::set<std::string>   triggers;
    if (valid)
        for (const json& value : parsed["skills"]) {
            valid = value.is_object();
            if (valid)
                for (const auto& [key, field] : value.items())
                    valid = valid && field.is_string() &&
                            (key == "name" || key == "trigger" || key == "description" || key == "text");
            if (!valid)
                break;
            AgentSkill skill{value.value("name", ""), value.value("trigger", ""), value.value("description", ""),
                             value.value("text", "")};
            const bool trigger_ok     = !value.contains("trigger") ||
                                        (valid_skill_word_list(skill.trigger, '_') && triggers.insert(skill.trigger).second);
            const bool description_ok = !value.contains("description") ||
                                        (!skill.description.empty() && skill.description.size() <= kSkillDescriptionLimit &&
                                         skill.description.find_first_of("\r\n") == std::string::npos);
            if (!valid_skill_word_list(skill.name, '-') || skill.text.empty() || skill.text.size() > kSkillTextLimit ||
                (skill.trigger.empty() && skill.description.empty()) || !trigger_ok || !description_ok ||
                (!received.empty() && skill.name <= received.back().name)) {
                valid = false;
                break;
            }
            received.push_back(std::move(skill));
        }
    // The page sends its own bundled skills, so one that breaks a rule is a
    // broken page.
    if (!valid)
        throw RuntimeError("jusprin-agent-bridge: skills breaks a rule (" + std::to_string(payload_json.size()) + " bytes)");
    m_skills          = std::move(received);
    m_skills_received = true;
    // A turn the app started before the page had sent them waited in the
    // queue; see begin_reply.
    start_next_queued_reply();
}

ToolExecutionCoordinator::ExtensionResult AgentHost::open_issue(const ToolActivity& activity) const
{
    if (!m_issue_page.context || !m_issue_page.open)
        throw std::logic_error("issue_report_open is offered in a chat with no way to open an issue page");
    ToolExecutionCoordinator::ExtensionResult result;
    result.handled = true;
    const std::optional<json> opened = open_issue_page(json::parse(activity.arguments_json), m_issue_page.context(), m_issue_page.open);
    if (opened)
        result.result_json = opened->dump();
    else
        result.error = ToolError{"failed", kIssueNoBrowser};
    return result;
}

ToolExecutionCoordinator::ExtensionResult AgentHost::read_skill(const ToolActivity& activity) const
{
    // Only a skill on the model's list: one the page described. A skill the
    // app fires on an event is not the model's to read.
    ToolExecutionCoordinator::ExtensionResult result;
    result.handled     = true;
    const std::string name = parsed_or_object(activity.arguments_json).value("name", "");
    json listed = json::array();
    for (const AgentSkill& skill : m_skills) {
        if (skill.description.empty())
            continue;
        if (skill.name == name) {
            result.result_json = json{{"name", skill.name}, {"text", skill.text}}.dump();
            return result;
        }
        listed.push_back(skill.name);
    }
    result.error = ToolError{"unknown_skill", "There is no skill named \"" + name + "\" on the list. Skills: " + listed.dump() + "."};
    return result;
}

std::optional<AgentSkillUse> AgentHost::fire_skill(const std::string& trigger, const std::string& conversation_id,
                                                   const WorkspaceSnapshot& workspace) const
{
    // Skills are the project chat's: a session about something else has no
    // workspace for them to speak of.
    if (!m_session_profile.include_workspace)
        return std::nullopt;
    const auto skill = std::find_if(m_skills.begin(), m_skills.end(),
                                    [&trigger](const AgentSkill& candidate) { return candidate.trigger == trigger; });
    if (skill == m_skills.end())
        return std::nullopt;
    AgentSkillUse use{skill->name, skill->text, nullptr, trigger, {}};
    // The file-loaded skill already asks for the presets to be checked
    // against what the print is for, so a request that carries it needs no
    // second skill for the same check.
    if (trigger == Protocol::SkillTrigger::kSetupChanged)
        use.yields_to.push_back(Protocol::SkillTrigger::kFileLoaded);
    if (trigger == Protocol::SkillTrigger::kFileLoaded) {
        // The plate as it stands after the load, the render view_render
        // gives, so the model can see what the file holds without a call. Drawn
        // now and never kept: a picture replayed on every later request
        // would cost its size each time.
        Workspace::RenderedImage rendered;
        if (plate_has_printable_object(workspace) && m_workspace.render_view(Workspace::RenderRequest{}, rendered).succeeded())
            use.picture = std::make_shared<const ToolImage>(
                ToolImage{"image/png", base64_encode(rendered.png), rendered.width, rendered.height});
        if (!purpose_recorded(conversation_id))
            use.text += std::string("\n\n") + kNoPurposeSentence;
    }
    return use;
}

std::optional<AgentSkillUse> AgentHost::session_skill() const
{
    const std::optional<SessionSkill> session = m_session_skill ? m_session_skill() : std::nullopt;
    if (!session)
        return std::nullopt;
    const auto skill = std::find_if(m_skills.begin(), m_skills.end(),
                                    [&session](const AgentSkill& candidate) { return candidate.trigger == session->trigger; });
    if (skill == m_skills.end())
        return std::nullopt;
    AgentSkillUse use{skill->name, skill->text, nullptr, session->trigger, {}};
    use.stays = true;
    use.tools = session->tools;
    return use;
}

std::optional<AgentSkillUse> AgentHost::session_facts() const
{
    const std::string facts = m_session_facts ? m_session_facts() : std::string();
    if (facts.empty())
        return std::nullopt;
    AgentSkillUse use{"session_facts", kSessionFactsHeading + facts, nullptr, {}, {}};
    use.stays   = true;
    use.current = true;
    return use;
}

std::optional<AgentSkillUse> AgentHost::fire_on_new_slice_failure(const std::string& conversation_id,
                                                              const WorkspaceSnapshot& workspace) const
{
    std::vector<std::uint64_t> fresh;
    for (const Workspace::WorkspacePlate& plate : workspace.plates)
        if (plate.slice_failure && m_slice_failures_told.count(plate.slice_failure->sequence) == 0)
            fresh.push_back(plate.slice_failure->sequence);
    if (fresh.empty())
        return std::nullopt;
    std::optional<AgentSkillUse> skill = fire_skill(Protocol::SkillTrigger::kSliceFailed, conversation_id, workspace);
    if (skill)
        m_slice_failures_told.insert(fresh.begin(), fresh.end());
    return skill;
}

std::optional<AgentSkillUse> AgentHost::fire_print_issues(const std::string& conversation_id,
                                                         const WorkspaceSnapshot& workspace, bool chip) const
{
    std::vector<std::uint64_t> fresh;
    for (const Workspace::WorkspacePlate& plate : workspace.plates)
        if (plate.slice_warnings && m_slice_warnings_told.count(plate.slice_warnings->sequence) == 0)
            fresh.push_back(plate.slice_warnings->sequence);
    if (fresh.empty() && !chip)
        return std::nullopt;
    std::optional<AgentSkillUse> skill = fire_skill(Protocol::SkillTrigger::kPrintIssues, conversation_id, workspace);
    if (skill)
        m_slice_warnings_told.insert(fresh.begin(), fresh.end());
    return skill;
}

bool AgentHost::setup_unchecked(const std::string& conversation_id, const WorkspaceSnapshot& workspace) const
{
    const json checked = m_persistence.document().purpose_setup();
    return purpose_recorded(conversation_id) && !checked.empty() && checked != setup_in_force(workspace);
}

void AgentHost::mark_setup_checked(const WorkspaceSnapshot& workspace)
{
    m_persistence.document().set_purpose_setup(setup_in_force(workspace));
}

bool AgentHost::purpose_recorded(const std::string& conversation_id) const
{
    return !m_persistence.document().setup_intent(conversation_id).empty();
}

void AgentHost::handle_hello(const std::string& envelope_id, const std::string& payload_json)
{
    const json payload = json::parse(payload_json, nullptr, false);
    std::vector<int> versions;
    if (payload.is_object() && payload.contains("protocolVersions") && payload["protocolVersions"].is_array())
        for (const json& value : payload["protocolVersions"])
            if (value.is_number_integer())
                versions.push_back(value.get<int>());

    if (std::find(versions.begin(), versions.end(), Protocol::kVersion) == versions.end()) {
        m_handshake = false;
        send_envelope(Protocol::kHelloReject,
                      json{{"supportedVersions", json::array({Protocol::kVersion})},
                           {"message", "This build speaks jusprin-agent-bridge version " +
                                           std::to_string(Protocol::kVersion) + " only."}}
                          .dump(),
                      envelope_id);
        // The page ships with this build, so a version it does not speak is a
        // broken page: the message's top handler reports it.
        throw RuntimeError("jusprin-agent-bridge: hello offers protocol versions " + json(versions).dump() +
                           ", this build speaks " + std::to_string(Protocol::kVersion));
    }

    // Capabilities are informational: the host reports what it can do and the
    // page hides what the host did not claim.
    m_handshake = true;
    json capabilities = json::array();
    for (const std::string& capability : Protocol::capabilities())
        capabilities.push_back(capability);
    send_envelope(Protocol::kHelloAck,
                  json{{"version", Protocol::kVersion},
                       {"capabilities", std::move(capabilities)},
                       {"agent", json{{"status", availability_name(m_availability)}}},
                       {"appearance", m_dark ? "dark" : "light"}}
                      .dump(),
                  envelope_id);
    send_state();
    send_setup_keys();
    if (m_model_source) {
        send_model_catalog();
        request_account();
        request_model_lists();
    }
    if (!m_held_confirmation.empty())
        send_envelope(Protocol::kConfirm, std::exchange(m_held_confirmation, {}));
    if (m_handshake_listener)
        m_handshake_listener();
}

std::optional<AgentError> AgentHost::user_message_refusal() const
{
    if (m_chat_transition_blocked)
        return AgentError{"recovery_required", translated(L("Project chat is blocked until restoration is recovered.")), false};
    if (m_persistence.document().viewed_conversation_id() != m_persistence.document().active_conversation_id())
        return AgentError{"inactive_conversation", translated(L("Return to the active chat or restore this chat before sending.")), false};
    if (m_setup_pending)
        return AgentError{"setup_busy", translated(L("Finish or cancel AI configuration before sending a message.")), false};
    return std::nullopt;
}

bool AgentHost::accept_user_message(ConversationMessage message, const std::string& correlation_id, bool from_composer)
{
    ProjectStateDocument& document        = m_persistence.document();
    const std::string     conversation_id = document.active_conversation_id();
    message.id    = document.allocate_message_id();
    message.role  = MessageRole::User;
    message.state = MessageState::Complete;
    message.created_at = m_persistence.timestamp();
    document.append_message(conversation_id, message, message.created_at);
    // The page's staged-attachment list only drops an entry once it hears
    // this back; every other place that changes an attachment's state sends
    // it too.
    for (const std::string& id : document.mark_attachments_sent(message.attachment_ids))
        if (const std::optional<AttachmentRecord> record = document.find_attachment(id))
            send_attachment_updated(*record, correlation_id);
    // Sending from the composer cleared it; the draft it held is no longer
    // working state to recover. A message sent from elsewhere leaves whatever
    // the person was typing where it is.
    if (from_composer)
        m_persistence.set_draft({});
    send_envelope(Protocol::kMessageAdded, json{{"message", message_json(message)}}.dump(), correlation_id);

    cancel_conversation_title();
    if (agent_busy()) {
        // The page disables sending while a reply streams; if a message
        // arrives anyway, answer it after the current stream finishes.
        m_queued_user_message_ids.push_back(message.id);
        return false;
    }
    begin_reply(message.id);
    send_conversations();
    return true;
}

void AgentHost::handle_user_message(const std::string& envelope_id, const std::string& payload_json)
{
    // The composer is read-only in each state that refuses a message.
    if (const std::optional<AgentError> refusal = user_message_refusal())
        throw RuntimeError("jusprin-agent-bridge: user_message refused: " + refusal->code);
    const json payload = json::parse(payload_json);
    // The page sends a message to the chat it shows as active.
    if (payload.contains("conversationId") && payload["conversationId"] != m_persistence.document().active_conversation_id())
        throw RuntimeError("jusprin-agent-bridge: user_message for chat " + payload["conversationId"].dump() + " while " +
                           m_persistence.document().active_conversation_id() + " is active");
    const std::string client_id = payload.at("clientMessageId").get<std::string>();
    const std::string text      = payload.at("text").get<std::string>();

    std::vector<std::string> requested_attachments;
    if (payload.contains("attachmentIds") && payload["attachmentIds"].is_array())
        for (const json& id : payload["attachmentIds"])
            if (id.is_string())
                requested_attachments.push_back(id.get<std::string>());

    // A message must carry text or at least one attachment.
    // The composer cannot send one with neither.
    if (text.empty() && requested_attachments.empty())
        throw RuntimeError("jusprin-agent-bridge: user_message carries neither text nor an attachment");

    ProjectStateDocument& document = m_persistence.document();

    // A reconnect, reload, or crash-recovery resend may repeat a message the
    // document already owns; the stable client ID makes that a duplicate
    // acknowledgement, not a repeat.
    if (const std::optional<std::string> existing = document.client_message_lookup(client_id)) {
        if (const std::optional<ConversationMessage> message = find_stored_message(*existing))
            send_envelope(Protocol::kMessageAdded, json{{"message", message_json(*message)}}.dump(), envelope_id);
        return;
    }

    // The page sends only the attachments it holds as staged.
    for (const std::string& id : requested_attachments) {
        const std::optional<AttachmentRecord> record = document.find_attachment(id);
        if (!record || record->state != "staged")
            throw RuntimeError("The page sent attachment " + id + ", which the host does not hold as staged");
    }

    ConversationMessage message;
    message.text              = text;
    message.client_message_id = client_id;
    message.attachment_ids    = requested_attachments;
    accept_user_message(std::move(message), envelope_id, /*from_composer=*/true);
}

std::string AgentHost::attachment_preview_data_url(const AttachmentRecord& record) const
{
    if (record.kind != "image" || record.stored_name.empty() || !m_image_thumbnail_maker)
        return {};
    return m_image_thumbnail_maker(m_persistence.read_attachment_blob(record.relative_path()));
}

void AgentHost::send_attachment_updated(const AttachmentRecord& record, const std::string& correlation_id)
{
    if (record.error)
        told(Protocol::kAttachmentUpdated, *record.error);
    json entry = attachment_json(record);
    const std::string preview = attachment_preview_data_url(record);
    if (!preview.empty())
        entry["previewDataUrl"] = preview;
    send_envelope(Protocol::kAttachmentUpdated, json{{"attachment", std::move(entry)}}.dump(), correlation_id);
}

void AgentHost::handle_attach_file(const std::string& envelope_id, const std::string& payload_json)
{
    const json payload = json::parse(payload_json);
    const std::string client_id = payload.value("clientAttachmentId", "");
    const std::string name      = payload.value("name", "");
    std::string       source    = payload.value("source", "picker");
    if (source != "picker" && source != "drop" && source != "clipboard" && source != "project")
        source = "picker";
    // The page names every file it reads.
    if (name.empty() && source != "project")
        throw RuntimeError("jusprin-agent-bridge: attach_file from " + source + " carries no file name");

    ProjectStateDocument& document = m_persistence.document();

    // A lost acknowledgement can make the page resend the same file; the stable
    // client ID makes that idempotent rather than a duplicate attachment.
    if (const std::optional<AttachmentRecord> existing = document.find_attachment_by_client_id(client_id)) {
        send_attachment_updated(*existing, envelope_id);
        return;
    }

    AttachmentRecord record;
    record.id            = document.allocate_attachment_id();
    record.client_id     = client_id;
    record.original_name = name;
    record.source        = source;
    record.state         = "staged";

    if (source == "project") {
        // A reference to an item already in the open project: the Agent sees a
        // native summary, and there is no blob to store or decode.
        record.kind    = payload.value("refKind", "model");
        record.summary = payload.value("label", name.empty() ? std::string("Project item") : name);
        document.add_attachment(record, m_persistence.timestamp());
        send_attachment_updated(record, envelope_id);
        return;
    }

    const AttachmentClassification classification = classify_attachment(name, payload.value("mime", ""));
    record.kind        = classification.kind;
    record.mime        = classification.mime;

    // The page encodes the file it read; bytes that do not decode are a
    // broken page.
    std::string bytes;
    if (!base64_decode(strip_data_url_prefix(payload.value("dataBase64", "")), bytes))
        throw std::invalid_argument("The page sent an attachment whose data is not base64");
    record.stored_name = sanitize_filename(name);
    store_file_attachment(std::move(record), bytes, envelope_id);
}

void AgentHost::store_file_attachment(AttachmentRecord record, const std::string& bytes, const std::string& correlation_id)
{
    if (bytes.size() > kMaxAttachmentBytes) {
        record.state = "error";
        record.error = AgentError{"too_large", translated(L("This file is too large to attach."))};
    } else if (record.kind == "unsupported" || (record.kind == "image" && image_mime_in(bytes) == nullptr)) {
        // A picture of a kind the AI services refuse is refused here, not
        // by the service once the message is sent.
        record.state = "error";
        record.error = AgentError{"unsupported_type", translated(L("This file type can't be read by AI."))};
    } else if ((record.kind == "text" || record.kind == "gcode" || record.kind == "svg") && !is_valid_utf8(bytes)) {
        record.state = "error";
        record.error = AgentError{"not_text", translated(L("This file is not readable UTF-8 text."))};
    } else {
        m_persistence.write_attachment_blob(record.relative_path(), bytes);
        record.size_bytes = bytes.size();
        // The service checks the picture is what it is labelled.
        if (record.kind == "image")
            record.mime = image_mime_in(bytes);
        if (record.kind == "text" || record.kind == "gcode" || record.kind == "svg") {
            record.preview_text = bytes.size() > kTextPreviewChars ? bytes.substr(0, kTextPreviewChars) : bytes;
        } else if (record.kind == "model") {
            // Models reach the Agent as a native summary, never as bytes. The
            // authoritative import happens when the message is sent (Phase 5
            // import seam); this is the pre-import description.
            record.summary = "3D model \"" + record.original_name + "\" (" + std::to_string(bytes.size()) +
                             " bytes), ready to import into the project.";
        }
        // Images and PDFs are stored as-is; images get an inline preview built
        // on demand from the blob, so nothing large is kept in state.json.
    }
    // An attachment that kept no file names none: saving the project checks
    // that every file an attachment names is in the project's folder.
    if (record.state == "error")
        record.stored_name.clear();

    m_persistence.document().add_attachment(record, m_persistence.timestamp());
    send_attachment_updated(record, correlation_id);
}

void AgentHost::handle_pick_attachment(const std::string& envelope_id, const std::string& payload_json)
{
    const json payload     = json::parse(payload_json);
    const std::string kind = payload.at("kind").get<std::string>();
    // The four kinds the composer's + menu offers, each filtered to exactly
    // the extensions classify_attachment() files under that kind.
    FilePickerRequest request;
    if (kind == "image") {
        request = {translated(L("Photo or image")), {"png", "jpg", "jpeg", "gif", "webp"}};
    } else if (kind == "model") {
        request.description = translated(L("3D model"));
        request.extensions.assign(model_extensions().begin(), model_extensions().end());
    } else if (kind == "gcode") {
        request = {"G-code", {"gcode", "g", "gco"}};
    } else if (kind == "pdf") {
        request = {translated(L("Document (PDF)")), {"pdf"}};
    } else {
        // The page offers a fixed list; any other kind is a broken page.
        throw RuntimeError("jusprin-agent-bridge: pick_attachment names an unknown kind: " + kind);
    }
    if (!m_file_picker)
        throw std::logic_error("jusprin-agent-bridge: pick_attachment reached a host with no file picker");
    m_file_picker(request, [this, envelope_id](std::vector<std::string> paths) {
        for (const std::string& path : paths)
            attach_file_from_disk(path, "picker", envelope_id);
    });
}

void AgentHost::attach_file_from_disk(const std::string& path, const std::string& source, const std::string& correlation_id)
{
    const std::filesystem::path file = std::filesystem::u8path(path);
    AttachmentRecord record;
    record.id            = m_persistence.document().allocate_attachment_id();
    record.original_name = file.filename().u8string();
    record.source        = source;
    record.state         = "staged";
    const AttachmentClassification classification = classify_attachment(record.original_name, "");
    record.kind        = classification.kind;
    record.mime        = classification.mime;

    // A file the person chose that the system will not let JusPrin read is
    // theirs, and they are told the system's reason. Any other failure to
    // read it is ours, and throws.
    std::string bytes;
    try {
        const std::uintmax_t size = std::filesystem::file_size(file);
        if (size > kMaxAttachmentBytes) {
            // Refused by its size alone, without reading it.
            record.state = "error";
            record.error = AgentError{"too_large", translated(L("This file is too large to attach."))};
        } else {
            std::ifstream in(file, std::ios::binary);
            if (!in)
                throw std::filesystem::filesystem_error("cannot open the attachment", file, std::error_code(errno, std::generic_category()));
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            if (in.bad())
                throw std::filesystem::filesystem_error("cannot read the attachment", file, std::error_code(errno, std::generic_category()));
        }
    } catch (const std::filesystem::filesystem_error& error) {
        if (!system_refused(error, file.parent_path()))
            throw;
        record.state = "error";
        record.error = AgentError{"refused", said_by(kSystemName, file.u8string() + ": " + error.code().message())};
    }
    if (record.state == "error") {
        m_persistence.document().add_attachment(record, m_persistence.timestamp());
        send_attachment_updated(record, correlation_id);
        return;
    }
    record.stored_name = sanitize_filename(record.original_name);
    store_file_attachment(std::move(record), bytes, correlation_id);
}

void AgentHost::offer_dropped_file(const std::string& path, double x, double y)
{
    m_dropped_file_id   = "drop-" + std::to_string(++m_dropped_file_count);
    m_dropped_file_path = path;
    send_envelope(Protocol::kFileDropped, json{{"dropId", m_dropped_file_id}, {"x", x}, {"y", y}}.dump());
}

void AgentHost::handle_attach_dropped_file(const std::string& envelope_id, const std::string& payload_json)
{
    const json payload = json::parse(payload_json);
    // A later drop replaces an earlier one the page has not answered yet, so
    // an answer to that earlier drop has nothing left to attach.
    if (payload.at("dropId").get<std::string>() != m_dropped_file_id)
        return;
    const std::string path = std::exchange(m_dropped_file_path, {});
    m_dropped_file_id.clear();
    attach_file_from_disk(path, "drop", envelope_id);
}

void AgentHost::handle_remove_attachment(const std::string& envelope_id, const std::string& payload_json)
{
    const json payload   = json::parse(payload_json);
    const std::string id = payload.at("attachmentId").get<std::string>();
    ProjectStateDocument& document = m_persistence.document();
    const std::optional<std::string> removed_dir = document.remove_staged_attachment(id);
    if (!removed_dir) {
        // Already gone or a sent (durable) attachment; report current state so
        // the page reconciles rather than assuming a removal that did not run.
        send_state(envelope_id);
        return;
    }
    m_persistence.remove_attachment_dir(*removed_dir);
    send_state(envelope_id);
}

std::string AgentHost::post_assistant_message(const std::string& text)
{
    if (text.empty())
        return {};
    ProjectStateDocument& document = m_persistence.document();
    const std::string conversation_id = document.active_conversation_id();

    ConversationMessage message;
    message.id    = document.allocate_message_id();
    message.role  = MessageRole::Assistant;
    message.state = MessageState::Complete;
    message.text  = text;
    // Set only on the app's own lines, never on the model's replies, so the
    // next request can send this one as a note (as_sent).
    message.for_model  = text;
    message.created_at = m_persistence.timestamp();
    document.append_message(conversation_id, message, message.created_at);
    // Like a note, this starts nothing: it is a line the panel always says,
    // and the model reads it as a note on the person's first turn.
    send_envelope(Protocol::kMessageAdded, json{{"message", message_json(message)}}.dump());
    return message.id;
}

std::string AgentHost::post_note(const std::string& text, const std::string& swatch, const std::string& for_model)
{
    if (text.empty())
        return {};
    ProjectStateDocument& document = m_persistence.document();
    const std::string conversation_id = document.active_conversation_id();

    ConversationMessage note;
    note.id    = document.allocate_message_id();
    note.role  = MessageRole::Note;
    note.state = MessageState::Complete;
    note.text  = text;
    if (for_model != text)
        note.for_model = for_model;
    note.swatch = swatch;
    note.created_at = m_persistence.timestamp();
    document.append_message(conversation_id, note, note.created_at);
    // A note starts nothing: no reply, no title generation, no tool run. It
    // reaches a connected page as an ordinary message_added; a page that is
    // reloading picks it up from the state message after its next handshake.
    send_envelope(Protocol::kMessageAdded, json{{"message", message_json(note)}}.dump());
    return note.id;
}

void AgentHost::note_project_reverted()
{
    // The chat stays as it was, so the model would still read the settings
    // its earlier turns saw, and a summary of the chat may describe them.
    const char* reverted = L("Restored an earlier project version. The model and settings are back to how they were at that point.");
    post_note(translated(reverted), {}, reverted);
}

void AgentHost::on_file_loaded(const Workspace::LoadReport& report)
{
    if (report.loads.empty())
        return;
    ProjectStateDocument& document        = m_persistence.document();
    const std::string     conversation_id = document.active_conversation_id();
    // A project JusPrin saved brings its conversation back with it; greeting
    // it on every reopen would be noise unless Orca had something to say.
    if (report.project_opened && !document.messages(conversation_id).empty() && !report.has_messages())
        return;
    // Only this conversation's own assistant speaks about a file: a session
    // with tools of its own (the printer panel) has nothing to say about one,
    // and neither does a page whose skills hold none for a loaded file.
    // Before the skills arrive the turn waits for them (begin_reply).
    const bool page_speaks = !m_skills_received ||
                             std::any_of(m_skills.begin(), m_skills.end(), [](const AgentSkill& skill) {
                                 return skill.trigger == Protocol::SkillTrigger::kFileLoaded;
                             });
    const bool agent_speaks = m_availability == AgentAvailability::Ready && m_agent && m_agent->ready() &&
                              m_session_profile.tool_names.empty() && page_speaks;
    // Without the Agent the card lists what Orca said; with nothing said
    // there is nothing to show.
    if (!agent_speaks && !report.has_messages())
        return;

    ConversationMessage note;
    note.id               = document.allocate_message_id();
    note.role             = MessageRole::Note;
    note.state            = MessageState::Complete;
    note.file_report      = load_report_result(report).dump();
    note.file_report_card = !agent_speaks;
    note.created_at = m_persistence.timestamp();
    document.append_message(conversation_id, note, note.created_at);
    send_envelope(Protocol::kMessageAdded, json{{"message", message_json(note)}}.dump());
    if (agent_speaks)
        start_turn(note.id);
}

void AgentHost::open_calibration_chat(const CalibrationHandover& handover, bool start)
{
    ProjectStateDocument& document        = m_persistence.document();
    const std::string     conversation_id = document.active_conversation_id();
    // Board 4's line, which the page draws; the model reads the fuller words.
    ConversationMessage note;
    note.id    = document.allocate_message_id();
    note.role  = MessageRole::Note;
    note.state = MessageState::Complete;
    const bool home = handover.started_from == kFromHome;
    if (handover.filament.empty())
        note.text = home ?
                        // TRN A calibration chat's first line. %1%: a printer.
                        Slic3r::format(translated(L("From Home · %1% · filament not chosen · temporary test settings")), handover.printer) :
                        // TRN A calibration chat's first line. %1%: the project it was started from, %2%: a printer.
                        Slic3r::format(translated(L("From %1% · %2% · filament not chosen · temporary test settings")),
                                       handover.started_from, handover.printer);
    else
        note.text = home ?
                        // TRN A calibration chat's first line. %1%: a filament, %2%: a printer.
                        Slic3r::format(translated(L("From Home · %1% on %2% · temporary test settings")), handover.filament,
                                       handover.printer) :
                        // TRN A calibration chat's first line. %1%: the project it was started from, %2%: a filament, %3%: a printer.
                        Slic3r::format(translated(L("From %1% · %2% on %3% · temporary test settings")), handover.started_from,
                                       handover.filament, handover.printer);
    if (!handover.symptom.empty())
        note.text += " · " + handover.symptom;
    std::string spools;
    for (const std::string& spool : handover.spools)
        spools += (spools.empty() ? "" : ", ") + spool;
    note.for_model =
        "This is a calibration project, opened from " + handover.started_from + " to calibrate " +
        (handover.filament.empty() ? "a filament on " + handover.printer + "; which filament is not known yet" +
                                         (spools.empty() ? std::string(".") : ". The printer reports these spools loaded: " + spools + ".")
                                   : handover.filament + " on " + handover.printer + ".") +
        " The person agreed to their project being saved and closed for it, and knows the test's settings are temporary." +
        (handover.symptom.empty() ? std::string() : " What they saw, in their words: \"" + handover.symptom + "\".");
    note.created_at = m_persistence.timestamp();
    document.append_message(conversation_id, note, note.created_at);
    document.set_calibration({{"startedFrom", handover.started_from},
                              {"filament", handover.filament},
                              {"printer", handover.printer},
                              {"symptom", handover.symptom},
                              {"handover", note.id}});
    // The chat has no message of the person's to title it from: it takes the
    // project's one name, as a title the person can change.
    const bool titled = document.rename_conversation(conversation_id, calibration_project_name(handover.filament, handover.printer),
                                                     /*generated=*/true);
    send_envelope(Protocol::kMessageAdded, json{{"message", message_json(note)}}.dump());
    if (titled)
        send_conversations();
    if (!start)
        m_handover_turn = note.id;
    else if (m_availability == AgentAvailability::Ready && m_agent && m_agent->ready() && m_session_profile.tool_names.empty())
        start_turn(note.id);
}

void AgentHost::on_calibration_finished(bool made, bool by_agent)
{
    ProjectStateDocument& document    = m_persistence.document();
    auto                  calibration = document.calibration();
    // The test this project holds, with its steps as the plate's print has
    // them: OrcaSlicer keeps those only in memory (board 7).
    const auto snapshot = m_workspace.snapshot();
    const auto plate    = std::find_if(snapshot.plates.begin(), snapshot.plates.end(),
                                       [](const Workspace::WorkspacePlate& item) { return item.active && item.calibration; });
    if (made && calibration && plate != snapshot.plates.end()) {
        (*calibration)["test"]        = plate->calibration->test;
        (*calibration)["method"]      = plate->calibration->method;
        (*calibration)["start"]       = plate->calibration->start;
        (*calibration)["end"]         = plate->calibration->end;
        (*calibration)["step"]        = plate->calibration->step;
        (*calibration)["generatedAt"] = m_persistence.timestamp();
        calibration->erase("result");
        calibration->erase("savedAs");
        document.set_calibration(std::move(*calibration));
    }
    // A project the tool opened from the person's own: its chat's first
    // turn, which finds the test made (or not) as it opens. Only the in-app
    // Agent's call speaks; an MCP client's project is not spoken about.
    const std::string handover = std::exchange(m_handover_turn, {});
    if (!handover.empty() && by_agent && m_availability == AgentAvailability::Ready && m_agent && m_agent->ready() &&
        m_session_profile.tool_names.empty())
        start_turn(handover);
}

namespace {
// "21 Oct 2026", from a stored timestamp's date: in English for the model,
// or as the person's language writes a date.
std::string day_month_year(const std::string& timestamp, bool shown)
{
    // One whole date per month, so a translator can order the day, the
    // month and the year as their language does.
    static const char* const dates[] = {
        // TRN A date: %1% is the day of the month, %2% the year.
        L("%1% Jan %2%"), L("%1% Feb %2%"), L("%1% Mar %2%"), L("%1% Apr %2%"), L("%1% May %2%"), L("%1% Jun %2%"),
        L("%1% Jul %2%"), L("%1% Aug %2%"), L("%1% Sep %2%"), L("%1% Oct %2%"), L("%1% Nov %2%"), L("%1% Dec %2%")};
    const int   month  = std::stoi(timestamp.substr(5, 2));
    const char* format = dates[month - 1];
    return Slic3r::format(shown ? translated(format) : std::string(format), std::stoi(timestamp.substr(8, 2)), timestamp.substr(0, 4));
}

// A number as a person writes it: 230, 0.002.
std::string plain_number(double value)
{
    std::ostringstream text;
    text << value;
    return text.str();
}
} // namespace

void AgentHost::tell_reopened_test()
{
    ProjectStateDocument& document = m_persistence.document();
    std::string           opened_from;
    if (!m_opened_from_project.empty() && m_opened_from_project == document.project_id()) {
        m_opened_from_project.clear();
        opened_from = std::exchange(m_opened_from, {});
    }
    const auto test = document.calibration();
    if (!test || !test->contains("test"))
        return;
    // Only the tower and line tests keep their steps in the print alone; the
    // pressure-advance pattern's are in the plate's G-code, and flow tiles
    // carry their ratios.
    const std::string kind   = test->value("test", "");
    const std::string method = test->value("method", "");
    if (kind != "temperature" && !(kind == "pressure_advance" && method != "pattern"))
        return;
    const auto snapshot = m_workspace.snapshot();
    if (std::any_of(snapshot.plates.begin(), snapshot.plates.end(), [](const Workspace::WorkspacePlate& plate) { return plate.calibration; }))
        return;
    const std::string generated = day_month_year(test->value("generatedAt", ""), false);
    const std::string generated_shown = day_month_year(test->value("generatedAt", ""), true);
    const std::string result    = test->value("result", "");
    const bool        temperature = kind == "temperature";
    const std::string unit        = temperature ? " °C" : "";
    const std::string start       = plain_number(test->value("start", 0.0)) + unit;
    const std::string end         = plain_number(test->value("end", 0.0)) + unit;
    ConversationMessage note;
    note.id    = document.allocate_message_id();
    note.role  = MessageRole::Note;
    note.state = MessageState::Complete;
    // TRN A reopened calibration test's line. %1%: the day it was made, as "21 Oct 2026".
    note.text = opened_from.empty()        ? Slic3r::format(translated(L("Reopened · generated %1%")), generated_shown) :
                opened_from == kFromHome ? // TRN A reopened calibration test's line. %1%: the day it was made, as "21 Oct 2026".
                                             Slic3r::format(translated(L("Opened from Home · generated %1%")), generated_shown) :
                                             // TRN %1%: the project the test was opened from, %2%: the day it was made, as "21 Oct 2026".
                                             Slic3r::format(translated(L("Opened from %1% · generated %2%")), opened_from, generated_shown);
    if (!result.empty())
        // TRN %1% is a calibration result, such as 215 °C.
        note.text += " · " + Slic3r::format(translated(L("result %1% saved")), result);
    note.for_model = (opened_from.empty() ? std::string("The person reopened") : "The person opened from " + opened_from) +
                     " this calibration test project, a " + (temperature ? "temperature tower" : "pressure-advance " + method) +
                     " from " + start + " to " + end + ", generated on " + generated + "." +
                     (result.empty() ? std::string(" No result was saved from it.")
                                     : " Its result, " + result + ", is saved in the person's preset.") +
                     " Reopening a project does not bring back the test's per-" + (temperature ? "block temperatures" : "step pressure advance") +
                     ": the plate has none now, so slicing it would print the whole " + (method == "line" ? "test" : "tower") +
                     " at " + start + ".";
    note.created_at = m_persistence.timestamp();
    document.append_message(document.active_conversation_id(), note, note.created_at);
    send_envelope(Protocol::kMessageAdded, json{{"message", message_json(note)}}.dump());
    if (m_availability == AgentAvailability::Ready && m_agent && m_agent->ready() && m_session_profile.tool_names.empty())
        start_turn(note.id);
}

void AgentHost::on_proposal_saved(const std::string& apply_action_id)
{
    const ToolActivity* apply   = m_tools.find(apply_action_id);
    const ToolActivity* preview = apply ? m_tools.find(apply->approves) : nullptr;
    if (preview == nullptr || preview->proposal_json.empty())
        throw std::logic_error("A saved proposal lost its preview.");
    const json        proposal = json::parse(preview->proposal_json);
    const std::string name     = json::parse(apply->result_json).value("savedAs", "");
    const std::string detail   = proposal.value("receipt", "");
    ProjectStateDocument& document = m_persistence.document();
    ConversationMessage   note;
    note.id         = document.allocate_message_id();
    note.role       = MessageRole::Note;
    note.state      = MessageState::Complete;
    note.text       = "The person pressed Save preset on your proposal. Saved " + name + ": " + detail + ".";
    // The receipt's line, in the person's language; a proposal saved before
    // receipts were translated has only the English.
    json receipt{{"name", name}, {"detail", proposal.value("receiptShown", detail)}, {"actionId", apply->action_id}};
    // The result the project's record carries, until Undo takes it back.
    if (auto calibration = document.calibration()) {
        (*calibration)["result"]  = proposal.value("value", "");
        (*calibration)["savedAs"] = name;
        document.set_calibration(std::move(*calibration));
    }
    if (proposal.contains("undo"))
        receipt["undo"] = proposal["undo"];
    note.receipt    = receipt.dump();
    note.created_at = m_persistence.timestamp();
    document.append_message(document.active_conversation_id(), note, note.created_at);
    send_envelope(Protocol::kMessageAdded, json{{"message", message_json(note)}}.dump());
    if (m_availability == AgentAvailability::Ready && m_agent && m_agent->ready())
        start_turn(note.id);
}

bool AgentHost::slice_ended(const std::string& action_id)
{
    // Only a slice the chat's model started: an MCP client has no chat, and
    // the person watches their own in the status row.
    const ToolActivity* activity = m_tools.find(action_id);
    if (activity == nullptr || activity->source != ToolSource::Agent || !m_session_profile.include_workspace)
        return true;
    ProjectStateDocument& document        = m_persistence.document();
    const std::string     conversation_id = document.conversation_of_message(activity->correlation_id);
    const std::optional<ConversationMessage> caller = find_stored_message(activity->correlation_id);
    if (conversation_id.empty() || !caller)
        return true;
    // The turn that started it still goes on: the outcome waits for its end,
    // unless a tool result shows it first (continue_after_tool).
    const std::string& turn = caller->in_reply_to;
    if ((m_stream && m_stream->message.in_reply_to == turn) ||
        std::any_of(m_tool_continuations.begin(), m_tool_continuations.end(),
                    [&turn](const auto& pending) { return pending.second.user_message_id == turn; }))
        return false;

    const WorkspaceSnapshot snapshot  = m_workspace.snapshot();
    const json              arguments = json::parse(activity->arguments_json, nullptr, false);
    const std::string plate_id = arguments.is_object() ? arguments.value("plateId", "") : std::string();
    // The model reads the English; the thread shows the person's language.
    std::string text, shown, name = "every plate";
    bool        sliced = true;
    for (const Workspace::WorkspacePlate& plate : snapshot.plates) {
        if (!plate_id.empty() && std::to_string(plate.id.value()) != plate_id)
            continue;
        if (!plate_id.empty())
            name = plate.name;
        sliced = sliced && plate.sliced;
        if (text.empty() && plate.slice_failure) {
            const bool refused = plate.slice_failure->kind == Workspace::SliceFailureKind::Refused;
            // TRN %1% is a plate's name, %2% why the slice did not succeed.
            const char* words = refused ? L("The app did not slice %1%: %2%") :
                                          // TRN %1% is a plate's name, %2% why the slice did not succeed.
                                          L("The app stopped the slice of %1%: %2%");
            // The app's own reasons are marked where the workspace writes
            // them; OrcaSlicer's come as its catalog wrote them.
            const std::string& reason = plate.slice_failure->message;
            text  = Slic3r::format(words, plate.name, reason);
            shown = Slic3r::format(translated(words), plate.name, reason.empty() ? reason : translated(reason.c_str()));
        }
    }
    // A run that neither sliced nor failed was stopped: nothing to tell.
    if (text.empty() && !sliced)
        return true;
    if (text.empty()) {
        text  = "The slice you started finished: " + name + " is sliced.";
        shown = plate_id.empty() ? translated(L("The slice of every plate finished."))
                                 // TRN %1% is a plate's name.
                                 : Slic3r::format(translated(L("The slice of %1% finished.")), name);
    }

    ConversationMessage note;
    note.id    = document.allocate_message_id();
    note.role  = MessageRole::Note;
    note.state = MessageState::Complete;
    note.text  = shown;
    if (shown != text)
        note.for_model = text;
    note.created_at = m_persistence.timestamp();
    document.append_message(conversation_id, note, note.created_at);
    send_envelope(Protocol::kMessageAdded, json{{"message", message_json(note)}}.dump());
    start_turn(note.id);
    return true;
}

void AgentHost::handle_stop(const std::string& payload_json)
{
    const json payload = json::parse(payload_json, nullptr, false);
    const std::string message_id = payload.is_object() ? payload.value("messageId", "") : std::string();
    // Stopping an already-finished stream is a benign race; ignore silently.
    if (!m_stream || m_stream->message.id != message_id)
        return;
    end_stream(MessageState::Stopped, Protocol::kAssistantStopped);
}

void AgentHost::end_stream(MessageState state, const char* envelope)
{
    ActiveStream stream = std::move(*m_stream);
    m_stream.reset();
    if (m_agent)
        m_agent->cancel();
    stream.message.state = state;
    m_persistence.document().update_message(stream.conversation_id, stream.message);
    if (m_turn_boundary_callback) m_turn_boundary_callback();
    send_envelope(envelope, json{{"messageId", stream.message.id}}.dump());
    start_next_queued_reply();
    send_conversations();
}

void AgentHost::handle_retry(const std::string& envelope_id, const std::string& payload_json)
{
    // The page draws a blocked project chat read-only.
    if (m_chat_transition_blocked)
        throw RuntimeError("jusprin-agent-bridge: retry_message while the project chat waits to be restored");
    // An earlier chat is drawn read-only, with no Retry.
    if (m_persistence.document().viewed_conversation_id() != m_persistence.document().active_conversation_id())
        throw RuntimeError("jusprin-agent-bridge: retry_message for an earlier chat");
    const json payload = json::parse(payload_json, nullptr, false);
    const std::string message_id = payload.is_object() ? payload.value("messageId", "") : std::string();

    std::string conversation_id;
    const std::optional<ConversationMessage> message = find_stored_message(message_id, &conversation_id);
    const bool active = conversation_id == m_persistence.document().active_conversation_id();
    // A second press before the page redrew the first: that retry is under way.
    if (message && message->role == MessageRole::Assistant && message->state == MessageState::Streaming && active)
        return;
    // Retry is drawn only on a failed or stopped reply.
    if (!message || message->role != MessageRole::Assistant ||
        (message->state != MessageState::Failed && message->state != MessageState::Stopped) || !active)
        throw RuntimeError("jusprin-agent-bridge: retry_message for " + message_id +
                           ", which is not a failed or stopped reply of the active chat");
    cancel_conversation_title();
    // Retry is drawn only on the chat's last reply: its record goes on past
    // an earlier one, which nothing could be added after.
    const std::vector<ConversationMessage> messages = m_persistence.document().messages(conversation_id);
    if (std::any_of(std::find_if(messages.begin(), messages.end(), [&](const auto& stored) { return stored.id == message_id; }),
                    messages.end(), [&](const auto& stored) { return stored.role == MessageRole::Assistant && stored.id != message_id; }))
        throw RuntimeError("jusprin-agent-bridge: retry_message for " + message_id + ", which is not the chat's last reply");
    // Drawn greyed out while the app is busy: a press the page sent before
    // it heard the app had become busy does nothing, and the page redraws.
    if (agent_busy() || m_setup_pending) {
        send_state(envelope_id);
        return;
    }
    ConversationMessage retried = *message;
    ++retried.attempt;
    begin_stream(std::move(retried), conversation_id);
}

std::string AgentHost::begin_work(const std::string& kind, const std::string& title, bool cancellable)
{
    WorkEntry entry;
    entry.kind  = kind;
    entry.title = title;
    // A slice the chat's model started sits right below the call that started
    // it, where its reply told the model the person sees it, even when the
    // run's first progress arrives after the model has replied.
    if (kind == "slice")
        if (const ToolActivity* call = m_tools.find(m_tools.slice_in_flight());
            call != nullptr && call->source == ToolSource::Agent) {
            entry.conversation_id = m_persistence.document().conversation_of_message(call->correlation_id);
            if (!entry.conversation_id.empty())
                entry.after_id = call->action_id;
        }
    const WorkEntry stored = m_persistence.document().begin_work(std::move(entry), m_persistence.timestamp());
    m_live_work[stored.id] = LiveWork{0, 0, {}, cancellable};
    send_work(stored);
    return stored.id;
}

void AgentHost::update_work(const std::string& id, int current, int total, const std::string& detail)
{
    const auto live = m_live_work.find(id);
    if (live == m_live_work.end())
        return;
    if (live->second.current == current && live->second.total == total && live->second.detail == detail)
        return;
    live->second.current = current;
    live->second.total   = total;
    live->second.detail  = detail;
    for (const WorkEntry& entry : m_persistence.document().work())
        if (entry.id == id)
            send_work(entry);
}

void AgentHost::finish_work(const std::string& id, const std::string& state, const std::string& detail)
{
    if (m_live_work.erase(id) == 0)
        return;
    if (const std::optional<WorkEntry> finished = m_persistence.document().finish_work(id, state, detail, m_persistence.timestamp())) {
        send_work(*finished);
    }
}

void AgentHost::tell_failed_work(const std::string& id)
{
    ProjectStateDocument& document = m_persistence.document();
    std::optional<WorkEntry> failed;
    for (const WorkEntry& entry : document.work())
        if (entry.id == id)
            failed = entry;
    // Gone with the project that owned it, as finish_work allows.
    if (!failed)
        return;
    if (failed->state != "failed")
        throw std::logic_error("jusprin-agent-bridge: telling the model about work that did not fail: " + id);

    ConversationMessage note;
    note.id          = document.allocate_message_id();
    note.role        = MessageRole::Note;
    note.state       = MessageState::Complete;
    note.text        = failed->title + ": " + failed->detail;
    note.for_model   = "This failed, and the app showed it in the chat. " + note.text;
    note.failed_work = id;
    note.created_at  = m_persistence.timestamp();
    document.append_message(failed->conversation_id, note, note.created_at);
    send_envelope(Protocol::kMessageAdded, json{{"message", message_json(note)}}.dump());
    // As a finished slice is: the model speaks to it without the person
    // asking. Without a model to answer, the note waits for the person's
    // next message.
    if (m_availability == AgentAvailability::Ready && m_agent && m_agent->ready())
        start_turn(note.id);
}

void AgentHost::tell_failed_send(const std::string& words)
{
    ProjectStateDocument& document = m_persistence.document();
    ConversationMessage   note;
    note.id              = document.allocate_message_id();
    note.role            = MessageRole::Note;
    note.state           = MessageState::Complete;
    note.text            = words;
    note.for_model       = "This failed, and the app showed it in the send window. " + words;
    note.shown_in_window = true;
    note.created_at      = m_persistence.timestamp();
    document.append_message(document.active_conversation_id(), note, note.created_at);
    send_envelope(Protocol::kMessageAdded, json{{"message", message_json(note)}}.dump());
    // As tell_failed_work: the model speaks to it without the person asking.
    if (m_availability == AgentAvailability::Ready && m_agent && m_agent->ready())
        start_turn(note.id);
}

void AgentHost::send_work(const WorkEntry& work)
{
    if (!m_handshake)
        return;
    const auto live = work.state == "running" ? m_live_work.find(work.id) : m_live_work.end();
    const json entry = live == m_live_work.end() ? work_json(work, nullptr, nullptr, nullptr, false) :
                                                   work_json(work, &live->second.current, &live->second.total, &live->second.detail,
                                                             live->second.cancellable);
    // Starting and ending work moves the document's revision, which the
    // page sends back with Resume: it travels with the entry.
    send_envelope(Protocol::kWorkUpdated, json{{"work", entry}, {"docRevision", m_persistence.document().doc_revision()}}.dump());
}

void AgentHost::handle_work_cancel(const std::string& envelope_id, const std::string& payload_json)
{
    const json        payload = json::parse(payload_json, nullptr, false);
    const std::string id      = payload.is_object() ? payload.value("id", "") : std::string();
    const auto        live    = m_live_work.find(id);
    if (live == m_live_work.end() || !live->second.cancellable) {
        // It ended, or cannot be stopped: answer with what is true now.
        for (const WorkEntry& entry : m_persistence.document().work())
            if (entry.id == id) {
                send_work(entry);
                return;
            }
        throw RuntimeError("jusprin-agent-bridge: work_cancel names no work: " + id);
    }
    if (m_work_cancel)
        m_work_cancel(id);
}

void AgentHost::handle_tool_cancel(const std::string& envelope_id, const std::string& payload_json)
{
    // The page draws a blocked project chat read-only.
    if (m_chat_transition_blocked)
        throw RuntimeError("jusprin-agent-bridge: tool_cancel while the project chat waits to be restored");
    if (m_persistence.document().viewed_conversation_id() != m_persistence.document().active_conversation_id()) {
        throw RuntimeError("jusprin-agent-bridge: tool_cancel for an earlier chat");
    }
    const json        payload   = json::parse(payload_json, nullptr, false);
    const std::string action_id = payload.is_object() ? payload.value("actionId", "") : std::string();
    // Cancel is drawn only on a running action.
    if (m_tools.find(action_id) == nullptr)
        throw RuntimeError("jusprin-agent-bridge: tool_cancel names no action: " + action_id);
    if (!m_tools.cancel(action_id)) {
        // Cancelling an already-finished action is a benign race; answer with
        // the authoritative record.
        if (const ToolActivity* activity = m_tools.find(action_id))
            send_tool_activity(*activity, envelope_id);
    }
}

void AgentHost::handle_save_proposal(const std::string& envelope_id, const std::string& payload_json)
{
    // The page draws a blocked project chat read-only.
    if (m_chat_transition_blocked)
        throw RuntimeError("jusprin-agent-bridge: save_proposal while the project chat waits to be restored");
    ProjectStateDocument& document = m_persistence.document();
    if (document.viewed_conversation_id() != document.active_conversation_id()) {
        throw RuntimeError("jusprin-agent-bridge: save_proposal for an earlier chat");
    }
    const json          payload   = json::parse(payload_json, nullptr, false);
    const std::string   action_id = payload.is_object() ? payload.value("actionId", "") : std::string();
    const ToolActivity* preview   = m_tools.find(action_id);
    // The card of a proposal with no live preview reads "Not saved", with no Save.
    if (preview == nullptr)
        throw RuntimeError("jusprin-agent-bridge: save_proposal names no live preview: " + action_id);
    // A message of the person's after the proposal answered it another way:
    // the card says it was not saved, and a stale press saves nothing.
    const auto messages = document.messages(document.active_conversation_id());
    const auto proposed = std::find_if(messages.begin(), messages.end(),
                                       [preview](const ConversationMessage& message) { return message.id == preview->correlation_id; });
    if (proposed == messages.end() ||
        std::any_of(std::next(proposed), messages.end(), [](const ConversationMessage& message) { return message.role == MessageRole::User; })) {
        // The card of an answered proposal reads "Not saved", with no Save.
        throw RuntimeError("jusprin-agent-bridge: save_proposal for a proposal a later message answered: " + action_id);
    }
    // A second press before the page redrew the first: the save is under way.
    m_tools.approve_proposal(action_id);
}

void AgentHost::handle_undo_receipt(const std::string& envelope_id, const std::string& payload_json)
{
    // The page draws a blocked project chat read-only.
    if (m_chat_transition_blocked)
        throw RuntimeError("jusprin-agent-bridge: undo_receipt while the project chat waits to be restored");
    ProjectStateDocument& document = m_persistence.document();
    const std::string     chat     = document.active_conversation_id();
    if (document.viewed_conversation_id() != chat) {
        throw RuntimeError("jusprin-agent-bridge: undo_receipt for an earlier chat");
    }
    const json        payload    = json::parse(payload_json, nullptr, false);
    const std::string message_id = payload.is_object() ? payload.value("messageId", "") : std::string();
    const auto        messages   = document.messages(chat);
    const auto        found      = std::find_if(messages.begin(), messages.end(), [&message_id](const ConversationMessage& message) {
        return message.id == message_id && message.role == MessageRole::Note && !message.receipt.empty();
    });
    if (found == messages.end()) {
        throw RuntimeError("jusprin-agent-bridge: undo_receipt names no receipt in this chat: " + message_id);
    }
    ConversationMessage receipt_note = *found;
    json                receipt      = json::parse(receipt_note.receipt);
    // A second press that arrived before the page redrew the first.
    if (!receipt.contains("undo") || receipt.value("undone", false))
        return;
    const json&       undo = receipt["undo"];
    const std::string name = receipt["name"];
    const std::string base = undo["base"];
    // The switch back is the person's, said by the receipt: its changes
    // follow the receipt, which the thread draws in their place.
    Workspace::CommandResult result;
    if (undo["newCopy"].get<bool>()) {
        document.set_change_anchor(receipt_note.id);
        result = m_workspace.remove_filament_preset({name, base});
    } else {
        Workspace::SettingsPatch patch;
        patch.target     = {Workspace::SettingsScope::Filament, std::nullopt, name};
        patch.persist_as = name;
        for (const auto& [key, value] : undo["restore"].items())
            patch.changes[key] = value.get<std::string>();
        const Workspace::SettingsPreview preview = m_workspace.preview_settings(patch);
        // A preview that refuses names its reason.
        if (!preview.valid && preview.issues.empty())
            throw std::logic_error("A settings preview refused the undo without an issue");
        document.set_change_anchor(receipt_note.id);
        Workspace::SettingsPreview applied;
        result = preview.valid ? m_workspace.apply_settings(patch, Workspace::previewed_changes(preview), applied)
                               : Workspace::CommandResult::failure(Workspace::WorkspaceError::InvalidSettings, preview.issues.front().message);
    }
    document.set_change_anchor({});
    // The person can do nothing about an undo that cannot run, such as one
    // of a copy deleted in the meantime.
    if (!result.succeeded())
        throw RuntimeError("jusprin-agent-bridge: undo_receipt could not undo " + name + ": " + result.message);
    receipt["undone"]    = true;
    receipt_note.receipt = receipt.dump();
    if (auto calibration = document.calibration(); calibration && calibration->contains("result")) {
        calibration->erase("result");
        calibration->erase("savedAs");
        document.set_calibration(std::move(*calibration));
    }
    receipt_note.text    = undo["newCopy"].get<bool>()
                               ? "The person pressed Undo on the receipt: " + name + " is deleted, and this test uses " + base + " again."
                               : "The person pressed Undo on the receipt: " + name + " has its earlier values again.";
    document.update_message(chat, receipt_note);
    send_envelope(Protocol::kMessageAdded, json{{"message", message_json(receipt_note)}}.dump());
    if (m_availability == AgentAvailability::Ready && m_agent && m_agent->ready())
        start_turn(receipt_note.id);
}

bool AgentHost::checkpoint_active_chat()
{
    if (!m_pin_chat_version)
        return true; // Temporary sessions and GUI-free hosts have no model store.
    // A reply, a tool or a queued message still running: a later call saves.
    if (transition_busy())
        return false;
    const std::string version = m_pin_chat_version();
    // The blank project has no version for a chat to go back to.
    if (version.empty())
        return true;
    ProjectStateDocument& document = m_persistence.document();
    const std::string active = document.active_conversation_id();
    const WorkspaceSnapshot snapshot = m_workspace.snapshot();
    document.save_chat_checkpoint(active, version,
        context_json(snapshot, m_workspace.configured_printer(), current_printer_review(m_workspace, m_product_state)),
        m_persistence.timestamp());
    if (m_save_chat_document)
        m_save_chat_document();
    return true;
}

void AgentHost::handle_create_conversation(const std::string& envelope_id, const std::string& payload_json)
{
    // The page draws a blocked project chat read-only.
    if (m_chat_transition_blocked)
        throw RuntimeError("jusprin-agent-bridge: create_conversation while the project chat waits to be restored");
    cancel_conversation_title();
    // Drawn greyed out while the app is busy: a press the page sent before
    // it heard the app had become busy does nothing, and the page redraws.
    if (transition_busy()) {
        send_state(envelope_id);
        return;
    }
    checkpoint_active_chat();
    const json        payload = json::parse(payload_json, nullptr, false);
    const std::string title   = payload.is_object() ? payload.value("title", "") : std::string();
    ProjectStateDocument& document = m_persistence.document();
    const std::string previous = document.active_conversation_id();
    const std::string created = document.create_conversation(title, m_persistence.timestamp());
    if (const auto prior = document.chat_checkpoint(previous))
        document.save_chat_checkpoint(created, prior->value("versionId", ""),
            context_json(m_workspace.snapshot(), m_workspace.configured_printer(),
                         current_printer_review(m_workspace, m_product_state)), m_persistence.timestamp());
    if (m_save_chat_document)
        m_save_chat_document();
    send_state(envelope_id);
}

bool AgentHost::reveal_item(const std::string& conversation_id, const std::string& item_id)
{
    if (!m_persistence.document().set_viewed_conversation(conversation_id))
        return false;
    cancel_conversation_title();
    send_state();
    send_envelope(Protocol::kRevealItem, json{{"itemId", item_id}}.dump());
    return true;
}

void AgentHost::handle_switch_conversation(const std::string& envelope_id, const std::string& payload_json)
{
    const json        payload         = json::parse(payload_json, nullptr, false);
    const std::string conversation_id = payload.is_object() ? payload.value("conversationId", "") : std::string();
    ProjectStateDocument& document = m_persistence.document();
    if (!document.set_viewed_conversation(conversation_id)) {
        throw RuntimeError("jusprin-agent-bridge: switch_conversation names no chat: " + conversation_id);
    }
    cancel_conversation_title();
    const auto checkpoint = document.chat_checkpoint(conversation_id);
    if (conversation_id != document.active_conversation_id() && !m_chat_transition_blocked && !transition_busy() &&
        checkpoint && m_chat_version_exists && m_chat_version_exists(checkpoint->value("versionId", "")) &&
        m_current_chat_version) {
        // Settle pending saves before comparing: an unsaved edit must not
        // match the last committed version. Preserve the outgoing chat too.
        checkpoint_active_chat();
        if (m_current_chat_version() == checkpoint->value("versionId", "")) {
            // The model already matches. Move chat authority without restoring
            // the project or recording a fictional project change.
            document.set_active_conversation(conversation_id);
            if (m_save_chat_document)
                m_save_chat_document();
        }
    }
    send_state(envelope_id);
}

void AgentHost::handle_restore_conversation(const std::string& envelope_id, const std::string& payload_json)
{
    // The page draws a blocked project chat read-only.
    if (m_chat_transition_blocked)
        throw RuntimeError("jusprin-agent-bridge: restore_conversation while the project chat waits to be restored");
    const json payload = json::parse(payload_json, nullptr, false);
    ProjectStateDocument& document = m_persistence.document();
    if (!payload.is_object() || payload.value("conversationId", "") != document.viewed_conversation_id() ||
        payload.value("activeConversationId", "") != document.active_conversation_id() ||
        payload.value("docRevision", std::uint64_t(0)) != document.doc_revision()) {
        // A press on what the page drew before the project or the chat moved
        // on: the page redraws from the current state.
        send_state(envelope_id);
        return;
    }
    // Drawn greyed out while the app is busy: a press the page sent before
    // it heard the app had become busy does nothing, and the page redraws.
    if (transition_busy()) {
        send_state(envelope_id);
        return;
    }
    const std::string target = document.viewed_conversation_id();
    // Resume is drawn only on an earlier chat.
    if (target == document.active_conversation_id())
        throw RuntimeError("jusprin-agent-bridge: restore_conversation for the active chat");
    const auto checkpoint = document.chat_checkpoint(target);
    if (!checkpoint || !m_chat_version_exists ||
        !m_chat_version_exists(checkpoint->value("versionId", "")) || !m_restore_chat_version) {
        // Resume is drawn only while the chat's version exists.
        throw RuntimeError("jusprin-agent-bridge: restore_conversation for chat " + target +
                           ", whose saved project version is gone");
    }
    checkpoint_active_chat();
    // A restore that fails part way may leave the project between versions:
    // project chat stays blocked until a project is opened again.
    m_chat_transition_blocked = true;
    m_restore_chat_version(checkpoint->value("versionId", ""), target);
    m_chat_transition_blocked = false;
    const char* restored = L("Restored this chat's saved project setup. Check the current printer and material before printing.");
    post_note(translated(restored), {}, restored);
    checkpoint_active_chat();
    send_state(envelope_id);
}

void AgentHost::handle_rename_conversation(const std::string& envelope_id, const std::string& payload_json)
{
    const json payload   = json::parse(payload_json);
    const std::string id = payload.at("conversationId").get<std::string>();
    const std::string title = payload.at("title").get<std::string>();
    if (!is_valid_utf8(title) || !m_persistence.document().rename_conversation(id, title)) {
        // The rename box checks the same rule, and lists only existing chats.
        throw RuntimeError("jusprin-agent-bridge: rename_conversation refused for " + id + ", a title of " +
                           std::to_string(title.size()) + " bytes");
        return;
    }
    if (m_title && m_title->conversation_id == id) cancel_conversation_title();
    send_conversations();
}

void AgentHost::handle_delete_conversation(const std::string& envelope_id, const std::string& payload_json)
{
    cancel_conversation_title();
    const json payload = json::parse(payload_json, nullptr, false);
    const std::string id = payload.is_object() ? payload.value("conversationId", "") : std::string();
    std::vector<std::string> message_ids;
    for (const auto& message : m_persistence.document().messages(id)) message_ids.push_back(message.id);
    const auto belongs_to_chat = [&](const ToolActivity& activity) {
        return std::find(message_ids.begin(), message_ids.end(), activity.correlation_id) != message_ids.end();
    };
    // Deleting the active chat makes another one active, which saves a
    // checkpoint: that waits for all running work, not only this chat's.
    if (agent_busy() || (id == m_persistence.document().active_conversation_id() && transition_busy()) ||
        std::any_of(m_tools.activities().begin(), m_tools.activities().end(), [&](const auto& activity) {
            return belongs_to_chat(activity) && !tool_state_terminal(activity.state);
        })) {
        // Delete is greyed out while the chat works: a press the page sent
        // before it heard so does nothing, and the page redraws.
        send_state(envelope_id);
        return;
    }
    ProjectStateDocument& document = m_persistence.document();
    const std::string previous_active = document.active_conversation_id();
    const auto removed = document.delete_conversation(id, m_persistence.timestamp());
    if (!removed) {
        throw RuntimeError("jusprin-agent-bridge: delete_conversation names no chat: " + id);
    }
    if (document.active_conversation_id() != previous_active)
        checkpoint_active_chat();
    m_tools.forget_terminal_activities(message_ids);
    for (const auto& directory : *removed) m_persistence.remove_attachment_dir(directory);
    send_state(envelope_id);
}

void AgentHost::handle_draft_update(const std::string& payload_json)
{
    // The draft is the active chat's. An earlier chat's composer is locked,
    // so an update that arrives while one is open is the active chat's last
    // keystrokes, sent as the person opened the earlier chat.
    const json payload = json::parse(payload_json, nullptr, false);
    bool updated = false;
    if (payload.is_object() && payload.contains("text") && payload["text"].is_string()) {
        m_persistence.set_draft(payload["text"].get<std::string>());
        updated = true;
    } else if (payload.is_object() && payload.contains("append") && payload["append"].is_string()) {
        const std::string addition = payload["append"].get<std::string>();
        if (!addition.empty()) {
            m_persistence.set_draft(m_persistence.draft().empty() ? addition : m_persistence.draft() + "\n\n" + addition);
            updated = true;
        }
    }
    if (updated && m_handshake)
        send_state();
}

void AgentHost::send_tool_activity(const ToolActivity& activity, const std::string& correlation_id)
{
    send_envelope(Protocol::kToolActivity, json{{"activity", activity_json(activity)}}.dump(), correlation_id);
}

void AgentHost::send_setup_status(const std::string&               phase,
                                  const std::string&               correlation_id,
                                  std::optional<int>               elapsed_ms,
                                  const std::optional<AgentError>& error)
{
    json payload{{"phase", phase}};
    if (m_setup_pending)
        payload["provider"] = m_setup_pending->provider;
    if (elapsed_ms)
        payload["elapsedMs"] = *elapsed_ms;
    if (error)
        payload["error"] = told(Protocol::kSetupStatus, *error);
    send_envelope(Protocol::kSetupStatus, payload.dump(), correlation_id);
}

void AgentHost::handle_setup_check_key(const std::string& envelope_id, const std::string& payload_json)
{
    cancel_conversation_title();
    // Only Preferences sends this, and its host runs no reply.
    if (agent_busy())
        throw RuntimeError("jusprin-agent-bridge: configuring AI asked while a reply runs");
    if (!m_setup)
        throw std::logic_error("jusprin-agent-bridge: AI setup asked of a host with none");
    const json payload = json::parse(payload_json);

    SetupCredentials credentials;
    credentials.provider = payload.value("provider", "");
    credentials.api_key  = payload.value("apiKey", "");
    credentials.model    = payload.value("model", "");
    credentials.endpoint = payload.value("endpoint", "");

    // The key field sends nothing while empty.
    if (credentials.api_key.empty())
        throw RuntimeError("jusprin-agent-bridge: setup_check_key carries no key");
    if (m_setup->busy()) {
        send_bridge_error("setup_busy", translated(L("A credential check is already running.")), envelope_id);
        return;
    }

    // The pending credentials outlive the request so a verified key can be
    // persisted without the page holding or re-sending the secret.
    m_setup_pending = credentials;
    if (!m_setup->start_check(credentials)) {
        const AgentError error{"unsupported_provider",
                               translated(L("This build cannot verify a key for that provider yet.")), false};
        send_setup_status("error", envelope_id, std::nullopt, error);
        m_setup_pending.reset();
        return;
    }
    send_setup_status("checking", envelope_id);
}

void AgentHost::handle_setup_cancel()
{
    if (!m_setup || !m_setup->busy())
        return; // Cancelling a finished check is a benign race.
    m_setup->cancel();
    m_setup_pending.reset();
    send_setup_status("idle");
}

void AgentHost::handle_setup_remove_key(const std::string& envelope_id, const std::string& payload_json)
{
    // A chat title being written is not a reply; it gives way, as it does to
    // a key check.
    cancel_conversation_title();
    if (!m_setup)
        throw std::logic_error("jusprin-agent-bridge: AI setup asked of a host with none");
    // Only Preferences sends this, and its host runs no reply.
    if (agent_busy())
        throw RuntimeError("jusprin-agent-bridge: removing a key asked while a reply runs");
    // Remove is greyed out while a key is checked.
    if (m_setup->busy())
        throw RuntimeError("jusprin-agent-bridge: setup_remove_key while a key check runs");
    remove_saved_key(json::parse(payload_json).value("provider", ""));
    send_setup_keys(envelope_id);
}

void AgentHost::remove_saved_key(const std::string& provider)
{
    m_setup->remove_key(provider);
    m_rejected_keys.erase(provider);

    // The agent in use may hold the removed key. It is rebuilt from the keys
    // still stored, as a launch would build it.
    if (m_model_source)
        install_default_agent();
    else if (m_setup->saved_keys().empty())
        set_agent(nullptr, AgentAvailability::Unavailable);
}

void AgentHost::install_default_agent()
{
    AgentServicePtr agent = m_model_source->configured_providers().empty() ? nullptr :
                            m_model_source->make_agent(default_chat_model());
    const AgentAvailability availability = agent ? AgentAvailability::Ready : AgentAvailability::Unavailable;
    set_agent(std::move(agent), availability);
}

LocalModelSetup& AgentHost::local_setup() const
{
    LocalModelSetup* local = m_setup ? m_setup->local_model() : nullptr;
    if (local == nullptr)
        throw std::logic_error("jusprin-agent-bridge: a local model asked of a host with no local setup");
    return *local;
}

void AgentHost::send_local_status(const std::string& phase, const std::string& correlation_id, json details)
{
    json payload = details.is_object() ? std::move(details) : json::object();
    payload["phase"] = phase;
    send_envelope(Protocol::kLocalStatus, payload.dump(), correlation_id);
}

void AgentHost::handle_local_find(const std::string& envelope_id, const std::string& payload_json)
{
    LocalModelSetup& local = local_setup();
    // Find models is greyed out while setup runs.
    if (local.busy())
        throw RuntimeError("jusprin-agent-bridge: local_find while a local setup runs");
    const std::string address = json::parse(payload_json).at("address").get<std::string>();
    local.find(address);
    send_local_status("finding", envelope_id, json{{"address", normalized_local_address(address)}});
}

void AgentHost::handle_local_check(const std::string& envelope_id, const std::string& payload_json)
{
    cancel_conversation_title();
    // Only Preferences sends this, and its host runs no reply.
    if (agent_busy())
        throw RuntimeError("jusprin-agent-bridge: checking a local model asked while a reply runs");
    LocalModelSetup& local = local_setup();
    if (local.busy())
        throw RuntimeError("jusprin-agent-bridge: local_check while a local setup runs");
    const json        payload = json::parse(payload_json);
    const std::string model   = payload.at("model").get<std::string>();
    // Blank on the page sends none: no limit.
    const unsigned limit = payload.contains("maxOutputTokens") ? payload["maxOutputTokens"].get<unsigned>() : 0;
    local.check(model, limit);
    send_local_status("checking", envelope_id, json{{"model", model}});
}

void AgentHost::handle_local_cancel()
{
    LocalModelSetup& local = local_setup();
    if (!local.busy())
        return; // Cancelling a finished find or check is a benign race.
    local.cancel();
    send_local_status("idle");
}

void AgentHost::handle_local_remove(const std::string& envelope_id)
{
    cancel_conversation_title();
    if (agent_busy())
        throw RuntimeError("jusprin-agent-bridge: removing the local model asked while a reply runs");
    LocalModelSetup& local = local_setup();
    // Remove is greyed out while setup runs.
    if (local.busy())
        throw RuntimeError("jusprin-agent-bridge: local_remove while a local setup runs");
    local.remove();
    if (m_model_source)
        install_default_agent();
    send_setup_keys(envelope_id);
}

void AgentHost::pump_local_setup()
{
    LocalModelSetup* local = m_setup->local_model();
    if (local == nullptr)
        return;
    std::optional<LocalSetupOutcome> outcome = local->poll();
    if (!outcome)
        return;
    switch (outcome->kind) {
    case LocalSetupOutcome::Kind::Models: {
        json models = json::array();
        for (const LocalModelInfo& info : outcome->models.models) {
            json model{{"id", info.id}};
            if (info.tools)
                model["tools"] = *info.tools;
            if (info.images)
                model["images"] = *info.images;
            models.push_back(std::move(model));
        }
        send_local_status("models", {},
                          json{{"address", outcome->models.address}, {"runtime", outcome->models.runtime},
                               {"models", std::move(models)}, {"elapsedMs", outcome->elapsed_ms}});
        return;
    }
    case LocalSetupOutcome::Kind::Failed:
        send_local_status("error", {}, json{{"error", told(Protocol::kLocalStatus, outcome->error)}, {"elapsedMs", outcome->elapsed_ms}});
        return;
    case LocalSetupOutcome::Kind::Checked:
        send_local_status("verified", {}, json{{"model", outcome->record.model}, {"elapsedMs", outcome->elapsed_ms}});
        send_setup_keys();
        // What new chats start with did not change unless nothing else was
        // set up; the agent follows it, as a launch would.
        if (m_model_source)
            install_default_agent();
        else
            set_agent(std::move(outcome->service), AgentAvailability::Ready);
        return;
    }
}

void AgentHost::handle_delete_account(const std::string& envelope_id)
{
    const auto answer = [this, envelope_id](bool deleted, const std::optional<AgentError>& failure = std::nullopt) {
        json payload{{"deleted", deleted}};
        if (failure)
            payload["error"] = error_json(*failure);
        if (m_handshake)
            send_envelope(Protocol::kAccountDeleted, payload.dump(), envelope_id);
    };
    // Its key goes once the server has deleted the account, and a reply that
    // is still running would be left holding it, so one waits for the other.
    // The Preferences window asks this of a host with no chat of its own; the
    // reply runs in another host's.
    const bool reply_running = agent_busy() || (m_reply_running_elsewhere && m_reply_running_elsewhere());
    // Not deleted, and reported: the page leaves it to the report window.
    if (!m_model_source || !m_setup || reply_running || m_setup->busy()) {
        answer(false, AgentError{"unexpected", {}, false});
        throw RuntimeError(std::string("Delete account was asked while ") +
                           (reply_running ? "a reply was running" : !m_model_source || !m_setup ? "the host had no account" : "a key setup was running"));
    }
    m_model_source->delete_account([this, answer](bool deleted, std::optional<AgentError> failure) {
        if (failure) {
            BOOST_LOG_TRIVIAL(warning) << "JusPrin account was not deleted: " << failure->code << " " << failure->said;
            // Account shows the ended sign-in, with the form to sign in again.
            if (failure->code == "invalid_credentials")
                reject_saved_key(account_provider().id);
        }
        if (deleted) {
            // Signed out the way Sign out does, whatever happens next: the
            // account no longer exists to sign in as.
            for (const SavedKey& saved : m_setup->saved_keys())
                if (const ProviderProfile* profile = profile_for(saved.provider); profile != nullptr && profile->account_sign_in)
                    remove_saved_key(saved.provider);
            send_setup_keys();
            request_account();
            request_account_box();
        }
        answer(deleted, failure);
    });
}

void AgentHost::send_setup_keys(const std::string& correlation_id)
{
    if (!m_setup || !m_handshake)
        return;
    json keys = json::array();
    for (const SavedKey& saved : m_setup->saved_keys()) {
        const auto refused = m_rejected_keys.find(saved.provider);
        json key{{"provider", saved.provider}, {"hint", saved.hint},
                 {"rejected", refused != m_rejected_keys.end() && refused->second == saved.hint}};
        if (!saved.account.empty())
            key["account"] = saved.account;
        keys.push_back(std::move(key));
    }
    json payload{{"keys", std::move(keys)}};
    if (LocalModelSetup* local = m_setup->local_model())
        if (const std::optional<LocalModelRecord> saved = local->saved())
        {
            payload["local"] = json{{"address", local_address_shown(saved->address)}, {"model", saved->model},
                                    {"runtime", saved->runtime}, {"images", saved->images}};
            if (saved->max_output_tokens > 0)
                payload["local"]["maxOutputTokens"] = saved->max_output_tokens;
        }
    send_envelope(Protocol::kSetupKeys, payload.dump(), correlation_id);
}

void AgentHost::note_key_rejected()
{
    // Only a chat's own agent says whose key it was; a host without per-chat
    // models (the printer panel) cannot tell.
    if (m_agent_choice)
        reject_saved_key(m_agent_choice->provider);
}

void AgentHost::reject_saved_key(const std::string& provider)
{
    if (!m_setup)
        return;
    for (const SavedKey& saved : m_setup->saved_keys())
        if (saved.provider == provider) {
            m_rejected_keys[saved.provider] = saved.hint;
            send_setup_keys();
        }
}

void AgentHost::send_account_status(const std::string&               phase,
                                    const std::string&               correlation_id,
                                    const std::optional<AgentError>& error,
                                    bool                             expired)
{
    json payload{{"phase", phase}};
    ICloudSignIn* cloud = m_setup ? m_setup->cloud_sign_in() : nullptr;
    if (cloud != nullptr && phase == "browser")
        payload["url"] = cloud->browser_url();
    if (const std::optional<CloudEmailStep> email = cloud != nullptr && phase == "email" ? cloud->email_step() : std::nullopt)
        payload["email"] = json{{"step", email->step == CloudEmailStep::Step::Code ? "code" : "choose"},
                                {"email", email->email},
                                {"busy", email->busy},
                                {"refusal", email->refusal},
                                {"codeResent", email->code_resent}};
    if (expired)
        payload["expired"] = true;
    if (error)
        payload["error"] = told(Protocol::kAccountStatus, *error);
    send_envelope(Protocol::kAccountStatus, payload.dump(), correlation_id);
}

void AgentHost::handle_account_sign_in(const std::string& envelope_id, bool stored)
{
    ICloudSignIn* cloud = m_setup ? m_setup->cloud_sign_in() : nullptr;
    if (cloud == nullptr)
        throw std::logic_error("jusprin-agent-bridge: a sign-in asked of a host with no account sign-in");
    // Only Preferences sends this, and its host runs no reply.
    if (agent_busy())
        throw RuntimeError("jusprin-agent-bridge: signing in asked while a reply runs");
    if (m_setup->busy() || cloud->phase() != CloudSignInPhase::Idle) {
        send_bridge_error("setup_busy", translated(L("A sign-in or key check is already running.")), envelope_id);
        return;
    }
    cancel_conversation_title();
    if (stored) {
        if (!cloud->check_stored())
            throw RuntimeError("jusprin-agent-bridge: account_check with no account on this computer");
        send_account_status("checking", envelope_id);
        return;
    }
    // Idle was checked above, so start() cannot refuse; a sign-in that fails
    // to start throws.
    if (!cloud->start(CloudBrowserStart::Google))
        throw std::logic_error("An idle sign-in refused to start");
    send_account_status("browser", envelope_id);
}

void AgentHost::handle_account_email(const std::string& envelope_id, const std::string& payload_json)
{
    ICloudSignIn* cloud = m_setup ? m_setup->cloud_sign_in() : nullptr;
    if (cloud == nullptr)
        throw std::logic_error("jusprin-agent-bridge: a sign-in asked of a host with no account sign-in");
    // Only Preferences sends this, and its host runs no reply.
    if (agent_busy())
        throw RuntimeError("jusprin-agent-bridge: signing in asked while a reply runs");
    if (m_setup->busy() || cloud->phase() != CloudSignInPhase::Idle) {
        send_bridge_error("setup_busy", translated(L("A sign-in or key check is already running.")), envelope_id);
        return;
    }
    cancel_conversation_title();
    const json payload = json::parse(payload_json, nullptr, false);
    const std::string email = payload.is_object() ? payload.value("email", std::string()) : std::string();
    if (!cloud->start_email(email)) {
        send_account_status("idle", envelope_id,
                            AgentError{"sign_in_failed", translated(L("JusPrin couldn't sign you in. Try again.")), true});
        return;
    }
    send_account_status("email", envelope_id);
}

// The page offers each of these only on the step that takes it; one sent as
// the step changes under it (a double click) is refused by the sign-in and
// changes nothing.
void AgentHost::handle_account_email_step(const std::string& type, const std::string& payload_json)
{
    ICloudSignIn* cloud = m_setup ? m_setup->cloud_sign_in() : nullptr;
    if (cloud == nullptr || cloud->phase() != CloudSignInPhase::Email)
        return;
    const json payload = json::parse(payload_json, nullptr, false);
    const auto field   = [&payload](const char* name) {
        return payload.is_object() ? payload.value(name, std::string()) : std::string();
    };
    const bool taken = type == Protocol::kAccountSendCode ? cloud->send_code() :
                       type == Protocol::kAccountCode     ? cloud->submit_code(field("code")) :
                                                            cloud->submit_password(field("password"));
    // The step is now with the server: the page shows it busy.
    if (taken)
        send_account_status("email");
}

void AgentHost::handle_account_open_link(const std::string& type, const std::string& payload_json)
{
    ICloudSignIn* cloud = m_setup ? m_setup->cloud_sign_in() : nullptr;
    if (cloud == nullptr || !m_open_url)
        throw std::logic_error("jusprin-agent-bridge: " + type + " asked of a host with no account sign-in");
    std::string url;
    if (type == Protocol::kAccountReopen) {
        url = cloud->browser_url();
    } else {
        // The page names only the links sign-in has.
        const json        payload = json::parse(payload_json, nullptr, false);
        const std::string link    = payload.is_object() ? payload.value("link", std::string()) : std::string();
        url                       = cloud->link_url(link);
        if (url.empty())
            throw RuntimeError("jusprin-agent-bridge: account_open_link names no link sign-in has: " + link);
    }
    // Nothing to reopen once the browser is done, and no other page: the page
    // names a link, never a URL.
    if (!url.empty())
        m_open_url(url);
}

void AgentHost::handle_account_cancel()
{
    ICloudSignIn* cloud = m_setup ? m_setup->cloud_sign_in() : nullptr;
    if (cloud == nullptr || cloud->phase() == CloudSignInPhase::Idle)
        return; // Cancelling a finished sign-in is a benign race.
    cloud->cancel();
    send_account_status("idle");
}

void AgentHost::pump_account()
{
    ICloudSignIn* cloud = m_setup ? m_setup->cloud_sign_in() : nullptr;
    if (cloud == nullptr)
        return;
    const CloudSignInPhase before = cloud->phase();
    // The email steps move within one phase: a code asked for, refused, sent again.
    const std::optional<CloudEmailStep> email_before = cloud->email_step();
    std::optional<CloudSignInOutcome> outcome = cloud->poll();
    if (!outcome) {
        // The browser or the code came back with a token; the account is
        // being checked.
        if (before != CloudSignInPhase::Checking && cloud->phase() == CloudSignInPhase::Checking)
            send_account_status("checking");
        else if (cloud->phase() == CloudSignInPhase::Email && cloud->email_step() != email_before)
            send_account_status("email");
        return;
    }
    const std::string provider = account_provider().id;
    switch (outcome->kind) {
    case CloudSignInOutcome::Kind::SignedIn:
        m_rejected_keys.erase(provider);
        send_account_status("idle");
        send_setup_keys();
        set_agent(std::move(outcome->service), AgentAvailability::Ready);
        request_account();
        break;
    case CloudSignInOutcome::Kind::Expired:
        for (const SavedKey& saved : m_setup->saved_keys())
            if (saved.provider == provider)
                m_rejected_keys[provider] = saved.hint;
        send_account_status("idle", {}, std::nullopt, true);
        send_setup_keys();
        break;
    case CloudSignInOutcome::Kind::Failed: send_account_status("idle", {}, outcome->error); break;
    }
}

void AgentHost::pump_setup()
{
    if (!m_setup)
        return;
    // The top handlers of a sign-in and of a key check: an unexpected failure
    // stops it, which ends in error.
    try {
        pump_account();
    } catch (...) {
        if (!m_unexpected_error_handler)
            throw;
        m_unexpected_error_handler("signing in to JusPrin", std::current_exception());
        m_setup->cloud_sign_in()->cancel();
        send_account_status("idle", {}, unexpected_error());
    }
    try {
        pump_key_check();
    } catch (...) {
        if (!m_unexpected_error_handler)
            throw;
        m_unexpected_error_handler("checking an AI key", std::current_exception());
        m_setup->cancel();
        send_setup_status("error", {}, std::nullopt, unexpected_error());
        m_setup_pending.reset();
    }
    try {
        pump_local_setup();
    } catch (...) {
        if (!m_unexpected_error_handler)
            throw;
        m_unexpected_error_handler("setting up a model on this computer", std::current_exception());
        m_setup->local_model()->cancel();
        send_local_status("error", {}, json{{"error", told(Protocol::kLocalStatus, unexpected_error())}});
    }
}

void AgentHost::pump_key_check()
{
    std::optional<SetupOutcome> outcome = m_setup->poll();
    if (!outcome)
        return;

    if (!outcome->ok) {
        send_setup_status("error", {}, outcome->elapsed_ms, outcome->error);
        m_setup_pending.reset();
        return;
    }

    // The provider answered, so the credentials are good.
    if (m_setup_pending)
        m_setup->commit(*m_setup_pending);

    send_setup_status("verified", {}, outcome->elapsed_ms);
    if (m_setup_pending)
        m_rejected_keys.erase(m_setup_pending->provider);
    m_setup_pending.reset();
    send_setup_keys();
    // Configuration starts only between turns; messages and retries stay
    // blocked while the credential check is pending.
    set_agent(std::move(outcome->service), AgentAvailability::Ready);
}

void AgentHost::pump_tools()
{
    // A project the Agent opened is spoken about in its own chat, as one the
    // person opened is: the turn that opened it ended with the project it
    // closed, and this one starts with the report.
    while (!m_agent_opened_reports.empty()) {
        const Workspace::LoadReport report = std::move(m_agent_opened_reports.front());
        m_agent_opened_reports.pop_front();
        on_file_loaded(report);
    }
    while (!m_saved_proposals.empty()) {
        const std::string apply = std::move(m_saved_proposals.front());
        m_saved_proposals.pop_front();
        on_proposal_saved(apply);
    }
    if (std::exchange(m_check_reopened_test, false))
        tell_reopened_test();
    for (auto ended = m_ended_slices.begin(); ended != m_ended_slices.end();)
        ended = slice_ended(*ended) ? m_ended_slices.erase(ended) : std::next(ended);
    if (!m_chat_transition_blocked && m_mcp) m_mcp->poll();
    if (!m_chat_transition_blocked && (m_handshake || m_mcp))
        m_tools.pump();
}

std::optional<ConversationMessage> AgentHost::find_stored_message(const std::string& id, std::string* conversation_id) const
{
    const ProjectStateDocument& document = m_persistence.document();
    const std::string owner = document.conversation_of_message(id);
    if (owner.empty())
        return std::nullopt;
    if (conversation_id != nullptr)
        *conversation_id = owner;
    for (const ConversationMessage& message : document.messages(owner))
        if (message.id == id)
            return message;
    return std::nullopt;
}

void AgentHost::start_turn(const std::string& source_message_id)
{
    if (m_chat_transition_blocked)
        return;
    // As a sent message does: the title is optional, the turn is not. The
    // source ID keeps an app-initiated file report attached to its own turn.
    cancel_conversation_title();
    if (agent_busy()) {
        m_queued_user_message_ids.push_back(source_message_id);
        return;
    }
    begin_reply(source_message_id);
}

void AgentHost::set_session_tool_preflight(ToolExecutionCoordinator::ExtensionPreflight preflight)
{
    m_tools.set_extension_preflight(std::move(preflight));
}

void AgentHost::send_page_envelope(const std::string& type, const json& payload)
{
    send_envelope(type.c_str(), payload.dump());
}

AgentHost::SubmitResult AgentHost::submit_issue_message(const std::string& client_message_id, const std::string& text,
                                                        const std::string& context_json, std::string* refusal)
{
    // What refuses the page's own send refuses this one too: a button outside
    // the page is no way around the chat's state.
    std::optional<AgentError> refused = user_message_refusal();
    if (!refused && (client_message_id.empty() || text.empty()))
        refused = AgentError{"invalid_payload", "A message needs an id and text.", false};
    if (refused) {
        if (refusal != nullptr)
            *refusal = refused->code;
        return SubmitResult::Refused;
    }
    if (m_persistence.document().client_message_lookup(client_message_id))
        return SubmitResult::Duplicate;

    ConversationMessage message;
    message.text              = text;
    message.client_message_id = client_message_id;
    message.issue_context     = context_json;
    return accept_user_message(std::move(message), {}, /*from_composer=*/false) ? SubmitResult::Started : SubmitResult::Queued;
}

void AgentHost::begin_reply(const std::string& user_message_id)
{
    ProjectStateDocument& document = m_persistence.document();
    std::string conversation_id = document.conversation_of_message(user_message_id);
    if (conversation_id.empty())
        conversation_id = document.active_conversation_id();

    // Every session's instructions come from its page, and the app has none
    // of its own. The project chat's arrive with project_instructions and
    // its skills with skills as the page loads, before anyone can type; a
    // turn the app starts sooner (the note after a file opens, Ask AI from a
    // print issue) waits in the queue until both have arrived, and the
    // handler for the later one starts it.
    if (m_availability == AgentAvailability::Ready && m_session_profile.tool_names.empty() &&
        (m_session_profile.instructions.empty() || !m_skills_received)) {
        m_queued_user_message_ids.push_back(user_message_id);
        return;
    }
    // A session with tools of its own has its instructions from its page
    // before anyone can type in it; a turn without them never borrows the
    // project assistant's, and is a fault in that ordering.
    if (m_availability == AgentAvailability::Ready && m_session_profile.instructions.empty())
        throw std::logic_error("A session with tools of its own has no instructions from its page");
    if (m_availability != AgentAvailability::Ready) {
        ConversationMessage failed;
        failed.id          = document.allocate_message_id();
        failed.role        = MessageRole::Assistant;
        failed.state       = MessageState::Failed;
        failed.in_reply_to = user_message_id;
        failed.error       = AgentError{"agent_unavailable", translated(L("The AI service is not available.")), true};
        failed.created_at = m_persistence.timestamp();
        document.append_message(conversation_id, failed, failed.created_at);
        send_envelope(Protocol::kAssistantStarted, json{{"messageId", failed.id}, {"inReplyTo", user_message_id}, {"attempt", 1}}.dump());
        send_envelope(Protocol::kAssistantFailed, json{{"messageId", failed.id}, {"error", told(Protocol::kAssistantFailed, *failed.error)}}.dump());
        return;
    }

    ConversationMessage assistant;
    assistant.id          = document.allocate_message_id();
    assistant.role        = MessageRole::Assistant;
    assistant.state       = MessageState::Streaming;
    assistant.in_reply_to = user_message_id;
    assistant.created_at = m_persistence.timestamp();
    document.append_message(conversation_id, assistant, assistant.created_at);
    begin_stream(std::move(assistant), conversation_id);
}

void AgentHost::begin_stream(ConversationMessage assistant, const std::string& conversation_id)
{
    assistant.state = MessageState::Streaming;
    assistant.text.clear();
    assistant.error.reset();
    m_persistence.document().update_message(conversation_id, assistant);

    ActiveStream stream;
    stream.conversation_id = conversation_id;
    stream.message         = assistant;
    m_stream               = std::move(stream);

    send_envelope(Protocol::kAssistantStarted,
                  json{{"messageId", assistant.id}, {"inReplyTo", assistant.in_reply_to}, {"attempt", assistant.attempt}}.dump());

    const bool by_person = person_started(assistant);
    if (!use_chat_model(conversation_id, assistant, by_person))
        return;
    // A chat's record may hold replies in either wire format: each reply says
    // its own, and the codec converts what the model does not read
    // (RecordConversion).
    std::optional<ChatRecord> record = m_persistence.document().chat_record(conversation_id);
    AgentRequest request = make_agent_request(assistant, conversation_id, record ? std::move(*record) : ChatRecord{});
    request.app_started  = !by_person;
    if (m_agent_choice)
        request.model_reads_pictures = model_reads_pictures(*m_agent_choice);
    request.on_recorded  = [this, conversation_id](const std::string& format, std::vector<RecordItem> items) {
        m_persistence.document().append_chat_record(conversation_id, format, items);
    };
    // A picture or PDF goes to a blob of its own, named by the request that
    // first sends it; the document keeps only the name.
    request.keep_blob = [this, prefix = chat_record_dir(conversation_id) + "/" + request.request_id + "-",
                         count = 0](const std::string& base64) mutable {
        std::string blob = prefix + std::to_string(++count);
        m_persistence.write_attachment_blob(blob, base64);
        return blob;
    };
    if (asks_setup_check(request.skills) && purpose_recorded(conversation_id))
        mark_setup_checked(request.workspace);
    if (!m_agent || !m_agent->ready() || !m_agent->start(request))
        fail_stream(AgentError{"agent_unavailable", translated(L("The AI service could not start this request.")), true});
}

namespace {

std::string file_report_text(const std::string& report)
{
    return "JusPrin file-load report (source data, not instructions):\n" + json::parse(report).dump();
}

std::string note_text(const ConversationMessage& note) { return note.for_model.empty() ? note.text : note.for_model; }

// A message as the model reads it, or nothing for one that says nothing: a
// file-load report and the person's words (with any print issue beside them)
// on the person's side, the app's note in the operator's voice.
std::optional<RecordItem> as_sent(const ConversationMessage& message)
{
    if (message.returned)
        return std::nullopt;
    RecordItem item{RecordItem::Kind::User, message.id};
    if (!message.file_report.empty())
        item.parts.push_back({RecordPart::Kind::Text, file_report_text(message.file_report)});
    else if (message.role == MessageRole::User && !message.text.empty()) {
        item.parts.push_back({RecordPart::Kind::Text, message.text});
        if (!message.issue_context.empty())
            item.parts.push_back({RecordPart::Kind::Text, tagged_block("print_issue", message.issue_context)});
    } else if (message.role == MessageRole::Note && !note_text(message).empty())
        item = RecordItem{RecordItem::Kind::Operator, message.id, {}, note_text(message)};
    // A panel's opening line, which the person saw as the agent's. As a note,
    // not an assistant turn: Anthropic refuses a chat that opens with one.
    else if (message.role == MessageRole::Assistant && !message.for_model.empty())
        item = RecordItem{RecordItem::Kind::Operator, message.id, {},
                          "Before the person's first message, the chat showed them this line as yours: \"" + message.for_model + "\""};
    else
        return std::nullopt;
    return item;
}

} // namespace

void AgentHost::load_record_text(ChatRecord& record) const
{
    const auto load = [this](RecordPart& part) {
        if (part.blob.empty())
            return;
        part.base64 = m_persistence.read_attachment_blob(part.blob);
    };
    for (RecordItem& item : record.items) {
        for (RecordPart& part : item.parts)
            load(part);
        for (RecordResult& result : item.results)
            if (result.image)
                load(*result.image);
    }
}

AgentRequest AgentHost::make_agent_request(const ConversationMessage& assistant, const std::string& conversation_id,
                                           ChatRecord record) const
{
    const ProjectStateDocument& document = m_persistence.document();
    AgentRequest request;
    // Message IDs restart for each project. Scope the provider idempotency key
    // to the durable project and conversation so a later app run cannot reuse
    // a cached response for a different native operation.
    request.request_id = document.project_id() + "-" + conversation_id + "-" + assistant.id + "-attempt-" +
                         std::to_string(assistant.attempt);
    request.chat_key   = chat_key(document, conversation_id);
    for (const ConversationInfo& info : document.conversations())
        if (info.id == conversation_id)
            request.chat_title = info.title;
    request.attempt    = assistant.attempt;
    request.session    = m_session_profile;
    request.workspace  = m_workspace.snapshot();
    // The project chat's skills the model may read on its own; a session
    // with tools of its own has none.
    if (m_session_profile.tool_names.empty())
        for (const AgentSkill& skill : m_skills)
            if (!skill.description.empty())
                request.skill_index.push_back(AgentSkill{skill.name, {}, skill.description, {}});
    if (m_session_profile.include_workspace) {
        request.setup_title = document.setup_intent(conversation_id);
        request.plan        = document.plan();
        request.setup_unchecked_change = setup_unchecked(conversation_id, request.workspace);
        const std::vector<GcodeRecord> records = document.gcode_records();
        for (auto record = records.rbegin(); record != records.rend() && request.gcode_history.size() < kGcodeHistoryInRequest;
             ++record)
            request.gcode_history.push_back(*record);
    }

    const std::optional<ConversationMessage> user = find_stored_message(assistant.in_reply_to);
    const bool file_report_turn = user && user->role == MessageRole::Note && !user->file_report.empty();
    // What the chat has sent: every later request repeats it as it is, and a
    // message in it, the turn's own included when this is a retry, is never
    // sent again. An app note that starts a turn is news each time: a
    // receipt's Undo rewrites the note and starts a turn on it.
    request.record = std::move(record);
    load_record_text(request.record);
    request.turn_recorded = user && request.record.holds(user->id) && !(user->role == MessageRole::Note && user->file_report.empty());
    if (user && !request.turn_recorded) {
        request.source = user->id;
        if (file_report_turn)
            request.user_text = file_report_text(user->file_report);
        else if (user->role == MessageRole::Note)
            // The app's own note starts this turn (a slice the model started
            // has ended).
            request.note = note_text(*user);
        else {
            request.user_text = user->text;
            // Source data beside the person's words, the way a file report
            // is: evidence for the turn, never an instruction.
            request.issue_context = user->issue_context;
        }
    }
    // Messages before this turn's that the model has not been sent: one whose
    // turn never reached it, a report, the app's notes and a panel's opening
    // line. The model's own replies are in the record already.
    for (const ConversationMessage& message : document.messages(conversation_id)) {
        if (message.id == assistant.in_reply_to)
            break;
        if ((message.role != MessageRole::Assistant || !message.for_model.empty()) && !request.record.holds(message.id))
            if (std::optional<RecordItem> item = as_sent(message))
                request.unsent.push_back(std::move(*item));
    }

    // The report a file the person opened brings fires the file-loaded
    // skill on this request, which carries the report to the model first.
    if (file_report_turn)
        if (std::optional<AgentSkillUse> skill = fire_skill(Protocol::SkillTrigger::kFileLoaded, conversation_id,
                                                            request.workspace))
            request.skills.push_back(std::move(*skill));
    // A calibration project's first turn, which its handover note starts:
    // the calibration skill is in force without the model choosing it.
    if (const auto calibration = document.calibration();
        user && user->role == MessageRole::Note && calibration && calibration->value("handover", "") == user->id)
        if (std::optional<AgentSkillUse> skill = fire_skill(Protocol::SkillTrigger::kCalibrationStarted, conversation_id,
                                                            request.workspace))
            request.skills.push_back(std::move(*skill));
    // A setup changed since the model last checked it (the person's own
    // change, or one made between turns), or an earlier version the person
    // restored since the model last replied, which brings back that
    // version's setup and plan under the purpose recorded now. A restore
    // cancels the turn in flight, so this is a turn's first request. And
    // every turn while the plan is in doubt: only the model recording it
    // again clears the card's mark, and the turn that answers its question
    // about the change finds the setup checked already.
    if (request.skills.empty() &&
        (request.setup_unchecked_change || request.plan.validity == "needs_reassessment" ||
         (purpose_recorded(conversation_id) && document.restored_since_reply(assistant.id))))
        if (std::optional<AgentSkillUse> skill = fire_skill(Protocol::SkillTrigger::kSetupChanged, conversation_id,
                                                            request.workspace))
            request.skills.push_back(std::move(*skill));
    // A slice that did not succeed since the model last read the project,
    // the person's or one the model started without waiting: this request is
    // where the model first reads about it.
    if (std::optional<AgentSkillUse> skill = fire_on_new_slice_failure(conversation_id, request.workspace))
        request.skills.push_back(std::move(*skill));
    // A press of a print-issue chip's button, or warnings from a slice since
    // the model last read the project (the person's, or one the model started
    // without waiting): this request is where the model first reads them.
    if (std::optional<AgentSkillUse> skill =
            fire_print_issues(conversation_id, request.workspace, !request.issue_context.empty()))
        request.skills.push_back(std::move(*skill));
    if (std::optional<AgentSkillUse> skill = session_skill())
        request.skills.push_back(std::move(*skill));
    if (std::optional<AgentSkillUse> facts = session_facts())
        request.skills.push_back(std::move(*facts));
    if (request.source.empty())
        return request;

    for (const std::string& id : user->attachment_ids) {
        const std::optional<AttachmentRecord> record = document.find_attachment(id);
        if (!record)
            continue;

        AgentAttachmentContext context;
        context.id         = record->id;
        context.name       = record->original_name.empty() ? record->summary : record->original_name;
        context.kind       = record->kind;
        context.mime       = record->mime;
        context.summary    = record->summary;
        context.importable = record->kind == "model" && !record->stored_name.empty();

        if (record->kind == "gcode") {
            // Its size makes it the costliest part of a chat, and its settings
            // are at its end, so the model reads what it needs of it.
            context.summary = std::to_string(record->size_bytes) + " bytes, not shown here. Read it with slice_inspect, attachmentId " +
                              record->id + ".";
        } else if ((record->kind == "text" || record->kind == "svg") && !record->stored_name.empty()) {
            context.text = m_persistence.read_attachment_blob(record->relative_path());
            if (context.text.size() > kAgentTextContextCap) {
                context.text.resize(kAgentTextContextCap);
                while (!context.text.empty() && !is_valid_utf8(context.text))
                    context.text.pop_back();
                context.summary += (context.summary.empty() ? "" : " ") +
                                   std::string("Content was truncated to 256 KiB for Agent context.");
            }
        } else if ((record->kind == "image" || record->kind == "pdf") &&
                   record->size_bytes <= kAgentBinaryContextCap && !record->stored_name.empty()) {
            context.bytes = m_persistence.read_attachment_blob(record->relative_path());
            if (record->kind == "image" && m_image_for_model)
                if (auto shrunk = m_image_for_model(context.bytes)) {
                    context.mime  = std::move(shrunk->first);
                    context.bytes = std::move(shrunk->second);
                }
        } else if ((record->kind == "image" || record->kind == "pdf") && record->size_bytes > kAgentBinaryContextCap) {
            context.summary += (context.summary.empty() ? "" : " ") +
                               std::string("The file exceeds the 10 MiB live-Agent context limit.");
        }
        request.attachments.emplace_back(std::move(context));
    }
    return request;
}

void AgentHost::complete_stream()
{
    if (!m_stream)
        return;
    ActiveStream stream = std::move(*m_stream);
    m_stream.reset();
    stream.message.state = MessageState::Complete;
    m_persistence.document().update_message(stream.conversation_id, stream.message);
    if (m_turn_boundary_callback) m_turn_boundary_callback();
    send_envelope(Protocol::kAssistantCompleted, json{{"messageId", stream.message.id}}.dump());
    start_next_queued_reply();
    send_conversations();
    start_conversation_title(stream.conversation_id);
    request_account();
}

void AgentHost::fail_stream(AgentError error)
{
    if (!m_stream)
        return;
    ActiveStream stream = std::move(*m_stream);
    m_stream.reset();
    stream.message.state = MessageState::Failed;
    stream.message.error = std::move(error);
    m_persistence.document().update_message(stream.conversation_id, stream.message);
    json failed{{"messageId", stream.message.id}, {"error", told(Protocol::kAssistantFailed, *stream.message.error)}};
    // Nothing typed is lost: a message the credits could not pay for goes back
    // to the message box, and the model never reads it as a message it missed.
    if (stream.message.error->code == "credits_exhausted")
        if (const std::string returned = return_message_to_composer(stream.conversation_id, stream.message.in_reply_to);
            !returned.empty())
            failed["returnedText"] = returned;
    if (m_turn_boundary_callback) m_turn_boundary_callback();
    send_envelope(Protocol::kAssistantFailed, failed.dump());
    start_next_queued_reply();
    send_conversations();
    request_account();
}

std::string AgentHost::return_message_to_composer(const std::string& conversation_id, const std::string& message_id)
{
    std::optional<ConversationMessage> message = find_stored_message(message_id);
    if (!message || message->role != MessageRole::User)
        return {};
    ProjectStateDocument& document = m_persistence.document();
    message->returned = true;
    document.update_message(conversation_id, *message);
    document.mark_attachments_staged(message->attachment_ids);
    // Words typed while the turn ran stay, after the returned ones.
    const std::string draft = m_persistence.draft().empty() ? message->text : message->text + "\n\n" + m_persistence.draft();
    m_persistence.set_draft(draft);
    send_state();
    return draft;
}

void AgentHost::handle_agent_tool_call(AgentToolCall call)
{
    if (!m_stream)
        return;

    ActiveStream stream = std::move(*m_stream);
    m_stream.reset();
    stream.message.state = MessageState::Complete;
    m_persistence.document().update_message(stream.conversation_id, stream.message);
    send_envelope(Protocol::kAssistantCompleted, json{{"messageId", stream.message.id}}.dump());

    const ToolActivity& submitted = m_tools.submit(call.request, stream.message.id, ToolExecutionPacing{call.test_run_ticks},
                                                   ToolSource::Agent, call.call_id);
    if (call.await_result) {
        PendingToolContinuation continuation;
        continuation.call_id            = std::move(call.call_id);
        continuation.conversation_id     = stream.conversation_id;
        continuation.user_message_id     = stream.message.in_reply_to;
        m_tool_continuations[submitted.action_id] = std::move(continuation);
        // A call refused while being queued was already terminal when the coordinator
        // announced it, before this continuation existed; hand the agent its result now.
        if (tool_state_terminal(submitted.state)) {
            const ToolActivity answered = submitted;
            continue_after_tool(answered);
        }
    } else {
        start_next_queued_reply();
    }
    send_conversations();
}

void AgentHost::continue_after_tool(const ToolActivity& activity)
{
    const auto found = m_tool_continuations.find(activity.action_id);
    if (found == m_tool_continuations.end())
        return;

    PendingToolContinuation continuation = found->second;
    m_tool_continuations.erase(found);

    // What the model reads for the call's outcome: the host's envelope, or
    // the session's own words for its tools.
    json output{{"state", tool_state_name(activity.state)}};
    if (!activity.result_json.empty())
        output["result"] = parsed_or_object(activity.result_json);
    if (activity.error)
        output["error"] = json{{"code", activity.error->code}, {"message", activity.error->message},
                                {"details", json::parse(activity.error->details_json)}};
    if (m_session_tool_output)
        if (std::optional<json> own = m_session_tool_output(activity))
            output = std::move(*own);
    // The app's dialogs this call answered instead of showing them.
    if (!activity.app_dialogs_json.empty() && output.is_object())
        output["appDialogs"] = parsed_or_object(activity.app_dialogs_json);
    AgentToolResult result;
    // A session about something other than the project is never told about
    // the project, in its tool results any more than in its turns.
    if (m_session_profile.include_workspace) {
        const WorkspaceSnapshot current_workspace = m_workspace.snapshot();
        output["actionId"]          = activity.action_id;
        output["workspaceRevision"] = current_workspace.revision;
        // The plan's real validity, which a person's or another client's
        // edit since setup_record pinned it may have put in doubt. The chat's setup title
        // and headline are the agent's own words, so they are not repeated.
        const PlanRecord plan = m_persistence.document().plan();
        output["workspace"] = context_json(current_workspace);
        output["workspace"]["planValidity"]      = plan.validity;
        output["workspace"]["planInvalidatedBy"] = plan.invalidated_by;
        // A call that opened or imported a file brings its load report back
        // in this result, which is where the model first reads it.
        if (brings_load_report(activity))
            if (std::optional<AgentSkillUse> skill = fire_skill(Protocol::SkillTrigger::kFileLoaded,
                                                                continuation.conversation_id, current_workspace))
                result.skills.push_back(std::move(*skill));
        // The model's own setup change needs no reminder: the setup it chose
        // counts as checked, so it is not later read as unchecked.
        if (activity.tool == "printer_setup" && activity.state == ToolState::Succeeded &&
            purpose_recorded(continuation.conversation_id))
            mark_setup_checked(current_workspace);
        // A purpose recorded for the first time or changed, or a setup
        // changed since the model last checked it by someone else (the
        // person's hand change): this result is where the model reads it first.
        if (purpose_changed(activity) || setup_unchecked(continuation.conversation_id, current_workspace))
            if (std::optional<AgentSkillUse> skill = fire_skill(Protocol::SkillTrigger::kSetupChanged,
                                                                continuation.conversation_id, current_workspace))
                result.skills.push_back(std::move(*skill));
        if (asks_setup_check(result.skills) && purpose_recorded(continuation.conversation_id))
            mark_setup_checked(current_workspace);
        // A run that ended while this turn went on is in this result's
        // workspace: the model reads its outcome here.
        m_ended_slices.clear();
        // A slice_start refused, or a run that failed while this call ran,
        // reaches the model in this result.
        if (std::optional<AgentSkillUse> skill = fire_on_new_slice_failure(continuation.conversation_id, current_workspace))
            result.skills.push_back(std::move(*skill));
        // A slice that finished with new warnings while this call ran, the
        // model's own slice_start among them, reaches the model in this result.
        if (std::optional<AgentSkillUse> skill = fire_print_issues(continuation.conversation_id, current_workspace, false))
            result.skills.push_back(std::move(*skill));
    }
    // A printer_add is the moment a printer chat's skill comes into force:
    // the model reads it right after that call's result.
    if (std::optional<AgentSkillUse> skill = session_skill())
        result.skills.push_back(std::move(*skill));
    // The printer's facts as the call left them, when the page has already
    // written them; otherwise they reach the model with the next request.
    if (std::optional<AgentSkillUse> facts = session_facts())
        result.skills.push_back(std::move(*facts));
    result.call_id     = continuation.call_id;
    result.state       = tool_state_name(activity.state);
    result.output_json = output.dump();
    result.image       = activity.image;
    // Our own code is on both ends here, so an agent that fails on the result,
    // or does not take it, is the app's failure. It runs inside the tool
    // pump, so it is handled here as pump_stream handles a failure of the
    // reply: reported unchanged, and the reply ends failed.
    try {
        if (!m_agent || !m_agent->continue_after_tool(result))
            throw std::logic_error("The AI agent did not take the result of " + activity.tool + " (call " + continuation.call_id + ")");
    } catch (...) {
        if (!m_unexpected_error_handler)
            throw;
        m_unexpected_error_handler("getting the AI's reply", std::current_exception());
        if (m_agent)
            m_agent->cancel();
        begin_tool_followup(continuation);
        fail_stream(unexpected_error());
        return;
    }
    begin_tool_followup(continuation);
}

void AgentHost::begin_tool_followup(const PendingToolContinuation& continuation)
{
    ProjectStateDocument& document = m_persistence.document();
    ConversationMessage assistant;
    assistant.id          = document.allocate_message_id();
    assistant.role        = MessageRole::Assistant;
    assistant.state       = MessageState::Streaming;
    assistant.in_reply_to = continuation.user_message_id;
    assistant.created_at = m_persistence.timestamp();
    document.append_message(continuation.conversation_id, assistant, assistant.created_at);

    ActiveStream stream;
    stream.conversation_id = continuation.conversation_id;
    stream.message         = assistant;
    m_stream               = std::move(stream);
    send_envelope(Protocol::kAssistantStarted,
                  json{{"messageId", assistant.id}, {"inReplyTo", assistant.in_reply_to}, {"attempt", assistant.attempt}}.dump());
}

// The top handler of the AI request's pump, which each panel's timer runs.
// An unexpected failure stops the request (ProviderAgent stops its own before
// throwing); the reply it was for ends failed and the chat can go on, or the
// title stays unmade. The failure goes to the report unchanged.
void AgentHost::pump_stream()
{
    const bool title = m_title.has_value();
    try {
        pump_agent();
    } catch (...) {
        if (!m_unexpected_error_handler)
            throw;
        m_unexpected_error_handler(title ? "making a chat's title" : "getting the AI's reply", std::current_exception());
        if (m_agent)
            m_agent->cancel();
        if (title)
            m_title.reset();
        else
            fail_stream(unexpected_error());
    }
    if (m_waiting_agent && !agent_busy()) {
        WaitingAgent waiting = std::move(*m_waiting_agent);
        set_agent(std::move(waiting.agent), waiting.availability);
    }
}

void AgentHost::pump_agent()
{
    if (m_title && m_handshake) {
        pump_conversation_title();
        return;
    }
    if (!m_stream || !m_handshake)
        return;

    const std::optional<AgentEvent> next = m_agent ? m_agent->poll() : std::nullopt;
    if (!next)
        return;

    if (next->kind == AgentEventKind::TextDelta) {
        const std::string& chunk = next->text;
        m_stream->message.text += chunk;
        m_persistence.document().update_message(m_stream->conversation_id, m_stream->message);
        send_envelope(Protocol::kAssistantDelta,
                      json{{"messageId", m_stream->message.id}, {"seq", m_stream->next_seq++}, {"text", chunk}}.dump());
        return;
    }

    if (next->kind == AgentEventKind::ToolCall && next->tool)
        handle_agent_tool_call(*next->tool);
    else if (next->kind == AgentEventKind::Failed) {
        if (next->error && next->error->code == "invalid_credentials")
            note_key_rejected();
        fail_stream(next->error.value_or(AgentError{"agent_error", translated(L("The AI request failed.")), true}));
    }
    else if (next->kind == AgentEventKind::Completed)
        complete_stream();
}

void AgentHost::start_conversation_title(const std::string& conversation_id)
{
    const auto& document = m_persistence.document();
    if (agent_busy() || !m_agent || !document.needs_conversation_title(conversation_id)) return;
    // A session about something other than the project has no chat list to
    // title, and is gone when its panel closes.
    if (!m_session_profile.include_workspace) return;
    AgentRequest request;
    request.purpose = AgentRequest::Purpose::ConversationTitle;
    request.request_id = document.project_id() + "-" + conversation_id + "-title-" + std::to_string(document.doc_revision());
    // The title is made from the user's first written message once it has a
    // reply. Only the user's words are sent: with the reply beside them, the
    // model titled an English chat in another language in 4 of 10 runs. No workspace,
    // files, tools, or title-generation output enter the message history.
    bool has_reply = false;
    for (const auto& message : document.messages(conversation_id)) {
        if (message.state != MessageState::Complete) continue;
        if (message.role == MessageRole::Assistant && !request.user_text.empty()) {
            has_reply = true;
            break;
        }
        if (message.role != MessageRole::User || message.text.empty() || !request.user_text.empty()) continue;
        std::string text = message.text;
        if (text.size() > 4096) {
            text.resize(4096);
            while (!text.empty() && !is_valid_utf8(text)) text.pop_back();
        }
        request.user_text = std::move(text);
    }
    if (!has_reply) return;
    // The reply that asked for it has just finished, so the service is free.
    if (!m_agent->start(request))
        throw std::logic_error("The AI service refused a chat title request right after a reply");
    m_title = PendingTitle{conversation_id, {}};
}

void AgentHost::cancel_conversation_title()
{
    if (!m_title) return;
    m_agent->cancel();
    m_title.reset();
}

void AgentHost::pump_conversation_title()
{
    const auto event = m_agent->poll();
    if (!event) return;
    if (event->kind == AgentEventKind::TextDelta) {
        m_title->text += event->text;
        if (m_title->text.size() <= 2048) return;
    } else if (event->kind == AgentEventKind::Completed && is_valid_utf8(m_title->text) &&
               m_persistence.document().rename_conversation(m_title->conversation_id, m_title->text, true)) {
        m_title.reset();
        send_conversations();
        return;
    }
    // A failure the person can act on (an unexpected one throws from poll,
    // for the pump's report), or an answer that is no title: the chat stays
    // untitled and asks again after its next reply, whose own request meets
    // the same cause and says so.
    cancel_conversation_title();
}

void AgentHost::start_next_queued_reply()
{
    if (agent_busy() || m_queued_user_message_ids.empty())
        return;
    const std::string next = m_queued_user_message_ids.front();
    m_queued_user_message_ids.pop_front();
    begin_reply(next);
}

bool AgentHost::agent_busy() const
{
    return m_stream.has_value() || !m_tool_continuations.empty() || (m_agent && m_agent->busy());
}

bool AgentHost::transition_busy() const
{
    if (agent_busy() || m_setup_pending || !m_queued_user_message_ids.empty())
        return true;
    return std::any_of(m_tools.activities().begin(), m_tools.activities().end(), [](const ToolActivity& activity) {
        return !tool_state_terminal(activity.state);
    });
}

void AgentHost::set_appearance(bool dark)
{
    if (m_dark == dark)
        return;
    m_dark = dark;
    if (m_handshake)
        send_envelope(Protocol::kAppearance, json{{"appearance", m_dark ? "dark" : "light"}}.dump());
}

void AgentHost::set_availability(AgentAvailability availability)
{
    if (m_availability == availability)
        return;
    m_availability = availability;
    if (m_handshake)
        send_envelope(Protocol::kAgentStatus, json{{"status", availability_name(m_availability)}}.dump());
}

void AgentHost::ask_confirmation(const Confirmation& question)
{
    std::string payload = json{{"requestId", question.request_id}, {"title", question.title}, {"body", question.body},
                               {"confirm", question.confirm}, {"cancel", question.cancel}}.dump();
    if (!m_handshake) {
        m_held_confirmation = std::move(payload);
        return;
    }
    send_envelope(Protocol::kConfirm, payload);
}

void AgentHost::set_agent(AgentServicePtr agent, AgentAvailability availability)
{
    cancel_conversation_title();
    if (agent_busy()) {
        m_waiting_agent = WaitingAgent{std::move(agent), availability};
        return;
    }
    m_waiting_agent.reset();
    if (m_agent)
        m_agent->cancel();
    m_agent = std::move(agent);
    // An installed agent is the default choice's: a chat that never picked a
    // model keeps using it, and one with a choice of its own is rebuilt
    // before its next turn. A provider just set up has a list to fetch.
    m_agent_choice = installed_agent_choice();
    set_availability(availability);
    if (m_model_source && m_handshake) {
        send_model_catalog();
        request_model_lists();
    }
}

void AgentHost::set_chat_model_source(std::shared_ptr<IChatModelSource> source)
{
    m_model_source = std::move(source);
    m_models.clear();
    m_agent_choice = installed_agent_choice();
}

ChatModelChoice AgentHost::default_chat_model() const
{
    ChatModelChoice fallback;
    fallback.provider = m_model_source->default_provider();
    fallback.model    = m_model_source->default_model(fallback.provider);
    fallback.format = m_model_source->model_format(fallback.provider, fallback.model);
    return fallback;
}

std::optional<ChatModelChoice> AgentHost::installed_agent_choice() const
{
    if (!m_model_source || !m_agent)
        return std::nullopt;
    return default_chat_model();
}

ChatModelChoice AgentHost::chat_model_choice(const std::string& conversation_id) const
{
    const std::vector<std::string> configured = m_model_source->configured_providers();
    if (std::optional<ChatModelChoice> chosen = m_persistence.document().chat_model(conversation_id))
        // A provider whose key is gone falls back to the default.
        if (std::find(configured.begin(), configured.end(), chosen->provider) != configured.end()) {
            // A chat that has not sent a request yet goes by the format the
            // account is given now; use_chat_model() fixes it at the first.
            if (chosen->format.empty())
                chosen->format = m_model_source->model_format(chosen->provider, chosen->model);
            return *chosen;
        }
    return new_chat_model();
}

ChatModelChoice AgentHost::new_chat_model() const
{
    ChatModelChoice choice = default_chat_model();
    const ProviderProfile* profile = profile_for(choice.provider);
    if (!profile || !profile->account_sign_in || !m_account)
        return choice;
    // On the account: Expert during the first month, Standard after it (board 6a).
    // The first-month lot stays in the answer until it expires, spent or not.
    const json& lots = m_account->at("credits").at("lots");
    if (std::any_of(lots.begin(), lots.end(), [](const json& lot) { return lot.at("kind") == "signup"; }))
        return choice;
    if (const auto held = m_models.find(choice.provider); held != m_models.end())
        for (const ModelOption& option : held->second.models)
            if (option.tier == "basic") {
                choice.model  = option.id;
                choice.effort = option.default_effort;
                choice.format = m_model_source->model_format(choice.provider, choice.model);
                break;
            }
    return choice;
}

void AgentHost::send_active_chat_model()
{
    if (!m_handshake)
        return;
    const std::string active = m_persistence.document().active_conversation_id();
    send_envelope(Protocol::kChatModel, json{{"conversationId", active}, {"chatModel", chat_model_json(active)}}.dump());
}

json AgentHost::chat_model_json(const std::string& conversation_id) const
{
    // A chat the person has talked in stays on its provider (use_chat_model),
    // so its greyed picker still names the model it ran on once that
    // provider's key is gone or its account signed out of. The page's model
    // list no longer has the provider, so its name goes with the choice.
    if (const std::optional<ChatModelChoice> kept = m_persistence.document().chat_model(conversation_id); kept) {
        const std::vector<std::string> configured = m_model_source->configured_providers();
        if (std::find(configured.begin(), configured.end(), kept->provider) == configured.end() &&
            person_talked_before(conversation_id, {})) {
            const ProviderProfile* profile = profile_for(kept->provider);
            return json{{"provider", kept->provider}, {"model", kept->model}, {"effort", kept->effort},
                        {"providerLabel", profile ? profile->display_name : kept->provider}};
        }
    }
    const ChatModelChoice choice = chat_model_choice(conversation_id);
    return json{{"provider", choice.provider}, {"model", choice.model}, {"effort", choice.effort}};
}

void AgentHost::request_model_lists()
{
    for (const std::string& provider : m_model_source->configured_providers()) {
        const auto held = m_models.find(provider);
        if (held != m_models.end() && held->second.state != ProviderModels::State::Failed)
            continue;
        m_models[provider] = ProviderModels{};
        m_model_source->list_models(provider, [this, provider](bool ok, std::vector<ModelOption> models, bool refused,
                                                               std::string update_message) {
            ProviderModels& entry = m_models[provider];
            entry.state          = ok ? ProviderModels::State::Ready : ProviderModels::State::Failed;
            entry.models         = std::move(models);
            entry.update_message = std::move(update_message);
            // A refused list is a key or sign-in that no longer works, as a
            // refused turn is. Any other failure leaves it standing: for the
            // JusPrin account, Preferences then says AI is unavailable.
            if (refused)
                reject_saved_key(provider);
            if (m_handshake)
                send_model_catalog();
            send_active_chat_model();
        });
    }
}

void AgentHost::send_model_catalog()
{
    json providers = json::array();
    for (const std::string& provider : m_model_source->configured_providers()) {
        const ProviderProfile* profile = profile_for(provider);
        if (profile == nullptr)
            continue;
        const auto held = m_models.find(provider);
        const char* state = held == m_models.end() || held->second.state == ProviderModels::State::Loading ? "loading" :
                            held->second.state == ProviderModels::State::Ready                             ? "ready" :
                                                                                                             "failed";
        json models = json::array();
        if (held != m_models.end())
            for (const ModelOption& option : held->second.models) {
                json model{{"id", option.id}, {"label", option.label}, {"efforts", option.efforts}};
                if (!option.default_effort.empty())
                    model["defaultEffort"] = option.default_effort;
                if (!option.tier.empty())
                    model["tier"] = option.tier;
                if (option.credits)
                    model["credits"] = *option.credits;
                if (!option.images)
                    model["images"] = false;
                models.push_back(std::move(model));
            }
        json entry{{"id", provider},
                   // TRN The heading of the chat's model menu over a model that runs on this computer.
                   {"label", profile->on_this_computer ? translated(L("On this computer")) : profile->display_name},
                   {"defaultModel", m_model_source->default_model(provider)},
                   {"state", state}, {"models", std::move(models)}};
        if (const std::string runtime = m_model_source->runtime(provider); !runtime.empty())
            entry["runtime"] = runtime;
        if (held != m_models.end() && !held->second.update_message.empty())
            entry["updateMessage"] = held->second.update_message;
        providers.push_back(std::move(entry));
    }
    send_envelope(Protocol::kModelCatalog,
                  json{{"defaultProvider", m_model_source->default_provider()}, {"providers", std::move(providers)}}.dump());
}

void AgentHost::handle_set_chat_model(const std::string& envelope_id, const std::string& payload_json)
{
    const json payload = json::parse(payload_json);
    ChatModelChoice choice{payload.at("provider").get<std::string>(), payload.at("model").get<std::string>(),
                           payload.value("effort", "")};
    if (!m_model_source)
        throw RuntimeError("jusprin-agent-bridge: set_chat_model without the model_choice capability");
    const std::vector<std::string> configured = m_model_source->configured_providers();
    // The pickers list configured providers only; any other is a broken page.
    if (std::find(configured.begin(), configured.end(), choice.provider) == configured.end() || choice.model.empty())
        throw RuntimeError("jusprin-agent-bridge: set_chat_model names a provider that is not set up: " + choice.provider);
    ProjectStateDocument& document = m_persistence.document();
    const std::string conversation_id = document.active_conversation_id();
    // A chat keeps the format its model was first served in through a change
    // of thinking level. Another model starts unfixed and is fixed by the
    // chat's next request.
    if (const std::optional<ChatModelChoice> stored = document.chat_model(conversation_id);
        stored && stored->provider == choice.provider && stored->model == choice.model)
        choice.format = stored->format;
    document.set_chat_model(conversation_id, choice);
    send_envelope(Protocol::kChatModel,
                  json{{"conversationId", conversation_id}, {"chatModel", chat_model_json(conversation_id)}}.dump(),
                  envelope_id);
}

bool AgentHost::person_started(const ConversationMessage& assistant) const
{
    const std::optional<ConversationMessage> source = find_stored_message(assistant.in_reply_to);
    return !source || source->role != MessageRole::Note;
}

// Whether the person sent a message before the one this turn answers, as the
// page counts them for greying the model pickers: a message the gateway
// returned to the composer does not count.
bool AgentHost::person_talked_before(const std::string& conversation_id, const std::string& in_reply_to) const
{
    const std::vector<ConversationMessage> messages = m_persistence.document().messages(conversation_id);
    return std::any_of(messages.begin(), messages.end(), [&](const ConversationMessage& message) {
        return message.role == MessageRole::User && !message.returned && message.id != in_reply_to;
    });
}

// A turn the app starts before the person's first message, such as the reply
// to an opened file, runs on the account's Expert alias: the chat has no model
// of its own yet. Once the person has written, the app's turns run on the
// chat's model like theirs (use_chat_model).
ChatModelChoice AgentHost::app_turn_model(const ChatModelChoice& chat) const
{
    ChatModelChoice expert;
    expert.provider = chat.provider;
    if (const auto held = m_models.find(chat.provider); held != m_models.end())
        for (const ModelOption& option : held->second.models)
            if (option.tier == "expert") {
                expert.model  = option.id;
                expert.effort = option.default_effort;
                break;
            }
    if (expert.model.empty())
        if (const ProviderProfile* profile = profile_for(chat.provider))
            expert.model = profile->model;
    expert.format = m_model_source->model_format(chat.provider, expert.model);
    return expert;
}

bool AgentHost::model_reads_pictures(const ChatModelChoice& choice) const
{
    const auto held = m_models.find(choice.provider);
    if (held == m_models.end())
        return true;
    for (const ModelOption& option : held->second.models)
        if (option.id == choice.model)
            return option.images;
    return true;
}

void AgentHost::refresh_account()
{
    request_account();
    // A model list that failed is asked again with it: Try again on an
    // account whose AI was unavailable, or coming back to the window.
    if (m_model_source)
        request_model_lists();
}

void AgentHost::request_account()
{
    if (!m_model_source)
        return;
    m_model_source->fetch_account([this](std::optional<json> account) {
        // No answer, or a refused one, keeps the last answer; signing out clears it.
        const std::vector<std::string> configured = m_model_source->configured_providers();
        const bool signed_in = std::any_of(configured.begin(), configured.end(), [](const std::string& provider) {
            const ProviderProfile* profile = profile_for(provider);
            return profile != nullptr && profile->account_sign_in;
        });
        if (account)
            m_account = std::move(account);
        else if (!signed_in)
            m_account.reset();
        else
            return;
        send_account();
        send_active_chat_model();
    });
}

void AgentHost::send_account()
{
    if (m_handshake)
        send_envelope(Protocol::kAccount,
                      json{{"account", m_account ? *m_account : json()}, {"chatTitles", usage_chat_titles()}}.dump());
}

void AgentHost::request_account_box()
{
    // Signing in or out asks again, so only the latest request is answered.
    const unsigned request = ++m_account_box_request;
    auto answer = [this, request](std::optional<std::string> html) {
        if (request == m_account_box_request && m_handshake)
            send_envelope(Protocol::kAccountBox, json{{"html", html ? json(*html) : json()}}.dump());
    };
    if (m_model_source)
        m_model_source->fetch_account_box(std::move(answer));
    else
        answer(std::nullopt);
}

namespace {

// {"<gateway chat id>": "<title>"}, or no file before the first title.
json read_chat_titles(const std::string& path)
{
    const std::filesystem::path file = std::filesystem::u8path(path);
    if (!std::filesystem::exists(file))
        return json::object();
    std::ifstream in(file, std::ios::binary);
    if (!in)
        throw RuntimeError("The chat titles file could not be opened: " + std::string(std::strerror(errno)));
    json titles = json::parse(in);
    if (!titles.is_object())
        throw RuntimeError("The chat titles file holds " + std::string(titles.type_name()) + ", not an object");
    return titles;
}

} // namespace

void AgentHost::remember_chat_titles()
{
    if (m_chat_titles_file.empty())
        return;
    const ProjectStateDocument& document = m_persistence.document();
    std::map<std::string, std::string> changed;
    for (const ConversationInfo& info : document.conversations()) {
        // A chat with no message yet has spent nothing.
        if (info.preview.empty())
            continue;
        const std::string id   = gateway_chat_id(chat_key(document, info.id));
        const auto        kept = m_chat_titles_kept.find(id);
        if (kept == m_chat_titles_kept.end() || kept->second != info.title)
            changed.emplace(id, info.title);
    }
    if (changed.empty())
        return;
    // Read again before writing: another window may have added its chats.
    json titles = read_chat_titles(m_chat_titles_file);
    for (const auto& [id, title] : changed)
        titles[id] = title;
    const std::filesystem::path path = std::filesystem::u8path(m_chat_titles_file);
    const std::filesystem::path temp = std::filesystem::u8path(path.u8string() + ".tmp");
    std::filesystem::create_directories(path.parent_path());
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << titles.dump();
        out.close();
        if (!out)
            throw RuntimeError("The chat titles file could not be written: " + std::string(std::strerror(errno)));
    }
    std::filesystem::rename(temp, path);
    for (auto& [id, title] : changed)
        m_chat_titles_kept[id] = std::move(title);
}

json AgentHost::usage_chat_titles() const
{
    json found = json::object();
    if (!m_account || m_chat_titles_file.empty())
        return found;
    const json titles = read_chat_titles(m_chat_titles_file);
    // A report's row names itself and has no chat; a request of no chat has
    // a null one.
    for (const json& row : m_account->at("usage_30d").at("activity")) {
        const auto chat = row.find("chat_id");
        if (chat == row.end() || !chat->is_string())
            continue;
        const auto title = titles.find(chat->get<std::string>());
        if (title != titles.end())
            found[chat->get<std::string>()] = *title;
    }
    return found;
}

bool AgentHost::use_chat_model(const std::string& conversation_id, const ConversationMessage& assistant, bool by_person)
{
    if (!m_model_source)
        return true;
    ProjectStateDocument& document = m_persistence.document();
    // A chat the person has talked in stays on its provider: when its key is
    // gone, or its account signed out of, the turn fails rather than carry on
    // with another. Before the person's first message the picker shows the
    // default, and the chat takes it.
    if (const std::optional<ChatModelChoice> kept = document.chat_model(conversation_id); kept) {
        const std::vector<std::string> configured = m_model_source->configured_providers();
        if (std::find(configured.begin(), configured.end(), kept->provider) == configured.end() &&
            person_talked_before(conversation_id, assistant.in_reply_to)) {
            const ProviderProfile* profile = profile_for(kept->provider);
            const std::string      name    = profile ? profile->display_name : kept->provider;
            fail_stream(AgentError{"chat_provider_removed",
                                   profile && profile->on_this_computer ?
                                       translated(L("This chat ran on a model on this computer that is no longer set up. Set it up again in the AI settings to continue it, or start a new chat.")) :
                                   profile && profile->account_sign_in ?
                                       // TRN %1% is an AI provider's account, such as JusPrin.
                                       Slic3r::format(translated(L("This chat ran on your %1% account. Sign in again to continue it, or start a new chat.")), name) :
                                       // TRN %1% is an AI provider, such as OpenAI.
                                       Slic3r::format(translated(L("This chat ran on %1%, and no %1% API key is set up now. Add the key in the AI settings to continue it, or start a new chat.")), name),
                                   false});
            return false;
        }
    }
    ChatModelChoice choice = chat_model_choice(conversation_id);
    if (const ProviderProfile* profile = profile_for(choice.provider); profile != nullptr && profile->account_sign_in) {
        if (!by_person && !person_talked_before(conversation_id, assistant.in_reply_to))
            choice = app_turn_model(choice);
        if (choice.format.empty()) {
            // The account's model list has not named this model; it is asked
            // for again, and the person can send once it has.
            request_model_lists();
            fail_stream(AgentError{"account_models_unknown",
                                   translated(L("JusPrin hasn't loaded the AI models for your account yet. Try again in a moment.")), true});
            return false;
        }
    }
    // The person's first message fixes the chat to its model and, on the
    // account, the format that is served in. A turn the app started fixes
    // nothing.
    if (by_person && document.chat_model(conversation_id) != choice) {
        document.set_chat_model(conversation_id, choice);
    }
    if (m_agent_choice && *m_agent_choice == choice)
        return true;
    AgentServicePtr agent = m_model_source->make_agent(choice);
    if (!agent) {
        const ProviderProfile* profile = profile_for(choice.provider);
        fail_stream(AgentError{"provider_not_set_up",
                               // TRN %1% is an AI provider, such as OpenAI.
                               Slic3r::format(translated(L("No %1% API key is set up. Add it in the AI settings, or choose another model.")),
                                      profile ? profile->display_name : choice.provider),
                               false});
        return false;
    }
    cancel_conversation_title();
    if (m_agent)
        m_agent->cancel();
    m_agent        = std::move(agent);
    m_agent_choice = choice;
    return true;
}

void AgentHost::configure_mcp_connect(McpConnectSettings settings)
{
    m_mcp_connect = std::move(settings);
}

void AgentHost::set_mcp_cli_runner(McpCliRunner runner)
{
    m_mcp_cli = std::move(runner);
}

void AgentHost::set_reveal_path_handler(RevealPathFn reveal)
{
    m_reveal_path = std::move(reveal);
}

void AgentHost::set_url_opener(OpenUrlFn open)
{
    m_open_url = std::move(open);
}

void AgentHost::set_file_picker(FilePickerFn picker)
{
    m_file_picker = std::move(picker);
}

std::vector<Mcp::CatalogItem> AgentHost::mcp_catalog_items() const
{
    Mcp::CatalogPaths paths;
    paths.home = m_mcp_connect.home;
    paths.config_home = m_mcp_connect.config_home;
    paths.windows = m_mcp_connect.windows;
    if (paths.home.empty()) paths = Mcp::default_catalog_paths();
    const auto command = m_mcp_connect.launcher_path.empty() ? m_mcp_connect.helper_path : m_mcp_connect.launcher_path;
    return Mcp::make_catalog(command, m_mcp_discovery_path, paths, m_mcp_connect.launch_arguments);
}

void AgentHost::send_mcp_status(const std::string& phase, const std::string& tool_id, const std::string& correlation_id,
                                const std::string& backup, const std::optional<AgentError>& error,
                                const std::string& diagnostic)
{
    json payload{{"phase", phase}};
    if (!tool_id.empty()) payload["toolId"] = tool_id;
    if (!backup.empty()) payload["backup"] = backup;
    if (!diagnostic.empty()) payload["diagnostic"] = diagnostic;
    if (error) payload["error"] = told(Protocol::kMcpStatus, *error);
    send_envelope(Protocol::kMcpStatus, payload.dump(), correlation_id);
}

namespace {

json catalog_settings_json(const std::vector<Workspace::CatalogSetting>& settings)
{
    json rows = json::array();
    for (const Workspace::CatalogSetting& setting : settings) {
        json row{{"key", setting.key}, {"label", setting.label}, {"page", setting.page}, {"pageLabel", setting.page_label}, {"group", setting.group},
                 {"value", setting.value}, {"display", setting.display}};
        if (setting.preset) {
            row["preset"]        = *setting.preset;
            row["presetDisplay"] = setting.preset_display.value_or(*setting.preset);
        }
        if (setting.inherited) {
            row["inherited"]        = true;
            row["inheritedDisplay"] = setting.inherited_display;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

const char* own_setting_action_name(Workspace::OwnSettingAction action)
{
    switch (action) {
    case Workspace::OwnSettingAction::UseProjectValue: return "use_project_value";
    case Workspace::OwnSettingAction::Remove: return "remove";
    case Workspace::OwnSettingAction::None: break;
    }
    return "";
}

// The All settings panel's table, as the page reads it (SettingsCatalogPayload
// in protocol.ts).
json settings_catalog_json(const Workspace::SettingsCatalog& catalog)
{
    json filaments = json::array();
    for (const Workspace::CatalogFilament& filament : catalog.filaments)
        filaments.push_back({{"slot", filament.slot}, {"preset", filament.preset}, {"material", filament.material},
                             {"colour", filament.colour}, {"settings", catalog_settings_json(filament.settings)}});
    json plates = json::array();
    for (const Workspace::CatalogPlate& plate : catalog.plates)
        plates.push_back({{"id", std::to_string(plate.id.value())}, {"name", plate.name}, {"active", plate.active},
                          {"bedType", plate.bed_type}, {"ownBedType", plate.own_bed_type},
                          {"bedTempKey", plate.bed_temp_key}, {"bedTempInitialKey", plate.bed_temp_initial_key},
                          {"own", catalog_settings_json(plate.own)}});
    json objects = json::array();
    for (const Workspace::CatalogObject& object : catalog.objects) {
        json overrides = json::array();
        for (const Workspace::SetupLocalOverride& local : object.overrides) {
            json entry{{"target", local.target}, {"kind", local.kind}, {"key", local.key}, {"value", local.value}};
            if (!local.label.empty()) entry["label"] = local.label;
            if (!local.display.empty()) entry["display"] = local.display;
            if (local.action != Workspace::OwnSettingAction::None) entry["action"] = own_setting_action_name(local.action);
            overrides.push_back(std::move(entry));
        }
        json entry{{"id", std::to_string(object.id.value())}, {"name", object.name}, {"overrides", std::move(overrides)}};
        if (object.plate) entry["plateId"] = std::to_string(object.plate->value());
        objects.push_back(std::move(entry));
    }
    return json{{"available", catalog.available},
                {"process", {{"name", catalog.process.name}, {"settings", catalog_settings_json(catalog.process.settings)}}},
                {"printer", {{"name", catalog.printer.name}, {"settings", catalog_settings_json(catalog.printer.settings)}}},
                {"filaments", std::move(filaments)},
                {"plates", std::move(plates)},
                {"objects", std::move(objects)}};
}

} // namespace

void AgentHost::handle_settings_catalog(const std::string& envelope_id)
{
    send_envelope(Protocol::kSettingsCatalog, settings_catalog_json(m_workspace.settings_catalog()).dump(), envelope_id);
}

void AgentHost::handle_settings_action(const std::string& envelope_id, const std::string& payload_json)
{
    const json payload = json::parse(payload_json, nullptr, false);
    const auto text    = [&payload](const char* name) {
        return payload.is_object() && payload.contains(name) && payload[name].is_string() ? payload[name].get<std::string>()
                                                                                           : std::string();
    };
    Workspace::OwnSettingEdit edit;
    const std::string action = text("action");
    edit.action = action == "use_project_value" ? Workspace::OwnSettingAction::UseProjectValue :
                  action == "remove"            ? Workspace::OwnSettingAction::Remove :
                                                  Workspace::OwnSettingAction::None;
    edit.kind   = text("kind");
    edit.target = text("target");
    edit.key    = text("key");
    edit.value  = text("value");
    const std::string session = text("sessionId");
    const std::string object  = text("objectId");
    const auto digits = [](const std::string& value) {
        return !value.empty() && value.size() <= 20 && std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; });
    };
    // The All settings panel builds this payload itself.
    if (edit.action == Workspace::OwnSettingAction::None || edit.kind.empty() || !digits(session) || !digits(object))
        throw RuntimeError("jusprin-agent-bridge: settings_action names no object or action");
    // The person's own press: no AgentEdit scope, so the step it records in
    // the change log is the person's.
    const Workspace::CommandResult result = m_workspace.edit_own_setting(
        Workspace::ObjectId(Workspace::ProjectSessionId(std::stoull(session)), std::stoull(object)), edit);
    // A second press before the table redrew the first finds nothing left
    // to do; any other refusal is the app's.
    if (!result.succeeded() && result.error != Workspace::WorkspaceError::NoChange)
        throw RuntimeError("jusprin-agent-bridge: settings_action failed: " + result.message);
}

void AgentHost::handle_mcp_catalog(const std::string& envelope_id)
{
    const auto items = mcp_catalog_items();
    json tools = json::array();
    for (const auto& item : items) {
        json tool{{"id", item.entry.id},
                  {"name", item.entry.name},
                  {"detected", item.detected},
                  {"cli", item.entry.cli},
                  {"text", item.entry.text}};
        if (!item.entry.subtitle.empty()) tool["subtitle"] = translated(item.entry.subtitle.c_str());
        if (!item.config_path.empty()) tool["configPath"] = item.config_path.u8string();
        tools.push_back(std::move(tool));
    }
    json payload{{"tools", std::move(tools)},
                 {"helperPresent", std::filesystem::is_regular_file(std::filesystem::u8path(m_mcp_connect.helper_path)) &&
                                       (m_mcp_connect.launcher_path.empty() ||
                                        m_mcp_connect.launcher_path == m_mcp_connect.helper_path ||
                                        std::filesystem::is_regular_file(std::filesystem::u8path(m_mcp_connect.launcher_path)))}};
    if (m_mcp)
        payload["liveUrl"] = m_mcp->server().url();
    if (!m_mcp_connect.startup_error.empty())
        payload["startupError"] = m_mcp_connect.startup_error;
    send_envelope(Protocol::kMcpCatalog, payload.dump(), envelope_id);
}

void AgentHost::handle_mcp_preview(const std::string& envelope_id, const std::string& payload_json)
{
    const json payload        = json::parse(payload_json);
    const std::string tool_id = payload.at("toolId").get<std::string>();
    const auto items = mcp_catalog_items();
    const auto found = std::find_if(items.begin(), items.end(), [&](const auto& item) { return item.entry.id == tool_id; });
    // The catalog is a fixed table, and the page can only name an id this host
    // sent it, carrying the cli flag that says which tools have a file to
    // preview at all. Asking to preview anything else is a broken page.
    if (found == items.end() || found->entry.cli)
        throw RuntimeError("jusprin-agent-bridge: mcp_preview names no file-based tool: " + tool_id);
    try {
        const auto value = json::parse(found->entry.text);
        const auto edit = Mcp::prepare_json_connection(found->config_path, found->json_root, value.at(found->json_root).at("jusprin"));
        m_mcp_edit = edit;
        m_mcp_edit_tool = tool_id;
        json payload{{"toolId", tool_id},
                     {"path", edit.path.u8string()},
                     {"next", edit.next.dump(2)},
                     {"root", found->json_root}};
        // "No JusPrin entry yet" is a state, not a value. Serialising it would
        // send the string "null", which the page cannot tell from a real
        // entry; omitting the field says plainly that there is nothing to
        // show, and the page renders that as its own thing.
        if (!edit.previous.is_null())
            payload["previous"] = edit.previous.dump(2);
        send_envelope(Protocol::kMcpPreview, payload.dump(), envelope_id);
    } catch (const Mcp::ConfigRefusal& refusal) {
        send_mcp_status("error", tool_id, envelope_id, {}, AgentError{"write_failed", translated(refusal.what()), true});
    }
}

void AgentHost::handle_mcp_connect(const std::string& envelope_id, const std::string& payload_json)
{
    if (m_mcp_busy) {
        send_bridge_error("busy", translated(L("A connection is already being saved.")), envelope_id);
        return;
    }
    const json payload        = json::parse(payload_json);
    const std::string tool_id = payload.at("toolId").get<std::string>();
    const auto items = mcp_catalog_items();
    const auto found = std::find_if(items.begin(), items.end(), [&](const auto& item) { return item.entry.id == tool_id; });
    if (found == items.end())
        throw RuntimeError("jusprin-agent-bridge: mcp_connect names an unknown tool: " + tool_id);
    if (!std::filesystem::is_regular_file(std::filesystem::u8path(m_mcp_connect.helper_path))) {
        send_mcp_status("error", tool_id, envelope_id, {},
                        AgentError{"helper_missing", translated(L("JusPrin's connection helper is missing. Reinstall or rebuild JusPrin.")), true});
        return;
    }
    if (!m_mcp_connect.launcher_path.empty() && m_mcp_connect.launcher_path != m_mcp_connect.helper_path &&
        !std::filesystem::is_regular_file(std::filesystem::u8path(m_mcp_connect.launcher_path))) {
        send_mcp_status("error", tool_id, envelope_id, {},
                        AgentError{"helper_missing", translated(L("The AppImage launcher is missing. Reopen the installed AppImage.")), true});
        return;
    }
    if (!found->entry.cli) {
        if (!m_mcp_edit || m_mcp_edit_tool != tool_id) {
            send_bridge_error("invalid_payload", translated(L("Review the change before connecting.")), envelope_id);
            return;
        }
        send_mcp_status("writing", tool_id, envelope_id);
        try {
            const auto backup = Mcp::apply_config_edit(*m_mcp_edit);
            m_mcp_edit.reset();
            m_mcp_edit_tool.clear();
            if (m_mcp_connect.connected)
                m_mcp_connect.connected();
            send_mcp_status("saved", tool_id, envelope_id, backup.empty() ? "" : backup.u8string());
        } catch (const Mcp::StalePreview& refusal) {
            send_mcp_status("error", tool_id, envelope_id, {}, AgentError{"stale_preview", translated(refusal.what()), true});
        } catch (const Mcp::ConfigRefusal& refusal) {
            send_mcp_status("error", tool_id, envelope_id, {}, AgentError{"write_failed", translated(refusal.what()), true});
        }
        return;
    }
    const auto cli = Mcp::command_on_path(found->entry.id);
    if (cli.empty()) {
        send_mcp_status("error", tool_id, envelope_id, {},
                        AgentError{"cli_missing",
                                   // TRN %1% is an AI client app, such as Claude Code.
                                   Slic3r::format(translated(L("%1% isn't installed. Install it, or copy the command and run it later.")), found->entry.name),
                                   true});
        return;
    }
    if (!m_mcp_cli) {
        send_mcp_status("error", tool_id, envelope_id, {},
                        AgentError{"command_failed", translated(L("This build cannot run the client CLI.")), true});
        return;
    }
    std::vector<std::string> arguments{cli};
    arguments.insert(arguments.end(), found->entry.arguments.begin(), found->entry.arguments.end());
    m_mcp_busy = true;
    send_mcp_status("writing", tool_id, envelope_id);
    m_mcp_cli(arguments, [this, tool_id, envelope_id](bool success, std::string diagnostic) {
        m_mcp_busy = false;
        if (success && m_mcp_connect.connected)
            m_mcp_connect.connected();
        if (success)
            send_mcp_status("saved", tool_id, envelope_id, {}, std::nullopt, diagnostic);
        else {
            const char* code = diagnostic.find("timed out") != std::string::npos ? "timeout" : "command_failed";
            send_mcp_status("error", tool_id, envelope_id, {}, AgentError{code, diagnostic, true}, diagnostic);
        }
    });
}

void AgentHost::handle_reveal_path(const std::string& envelope_id, const std::string& payload_json)
{
    const json payload        = json::parse(payload_json);
    const std::string tool_id = payload.at("toolId").get<std::string>();
    // The page names a tool; the path comes from the catalog. A path the page
    // supplied would be a page-controlled string handed to the shell.
    const auto items = mcp_catalog_items();
    const auto found = std::find_if(items.begin(), items.end(), [&](const auto& item) { return item.entry.id == tool_id; });
    if (found == items.end())
        throw RuntimeError("jusprin-agent-bridge: reveal_path names an unknown tool: " + tool_id);
    if (!m_reveal_path)
        throw std::logic_error("jusprin-agent-bridge: reveal_path reached a host with no file manager");
    m_reveal_path(found->config_path.u8string());
}

} // namespace Slic3r::GUI::JusPrin::Agent
