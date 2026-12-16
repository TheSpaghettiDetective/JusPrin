#include "ToolResults.hpp"
#include "slic3r/GUI/JusPrin/Workspace/Regions.hpp"
#include "slic3r/GUI/JusPrin/Workspace/SettingsSupport.hpp"
#include "slic3r/GUI/JusPrin/Workspace/UtcTime.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>

namespace Slic3r::GUI::JusPrin::Agent {
namespace {
using nlohmann::json;
std::string bounded(const std::string& value, std::size_t limit, bool& truncated)
{
    if (value.size() <= limit) return value;
    truncated = true;
    std::size_t end = limit;
    // Never split a UTF-8 code point.
    while (end && (static_cast<unsigned char>(value[end]) & 0xc0) == 0x80) --end;
    return value.substr(0, end);
}

std::string label(const std::string& value, bool& truncated) { return bounded(value, kToolLabelLimit, truncated); }
std::string text(const std::string& value, bool& truncated) { return bounded(value, kToolTextLimit, truncated); }
}

namespace {
json strings(const std::vector<std::string>& values, bool& truncated)
{
    json items = json::array();
    for (const auto& value : values) {
        if (items.size() == kToolListLimit) { truncated = true; break; }
        items.push_back(label(value, truncated));
    }
    return items;
}

json settings_context(Workspace::SettingsScope scope, const std::string& preset, const Workspace::WorkspaceSnapshot& snapshot,
                      bool& truncated)
{
    return {{"scope", Workspace::scope_name(scope)}, {"presetName", label(preset, truncated)},
            {"sessionId", std::to_string(snapshot.session.value())}, {"revision", snapshot.revision}};
}

json changes_result(const std::vector<Workspace::SettingChange>& changes, bool& truncated)
{
    json items = json::array();
    for (const auto& change : changes) {
        if (items.size() == kToolListLimit) { truncated = true; break; }
        items.push_back({{"key", change.key}, {"before", change.before}, {"after", change.after}});
    }
    return items;
}

json issues_result(const std::vector<Workspace::SettingIssue>& issues, bool& truncated)
{
    json items = json::array();
    for (const auto& issue : issues) {
        if (items.size() == kToolListLimit) { truncated = true; break; }
        auto item = setting_issue_result(issue);
        truncated = truncated || item["truncated"].get<bool>();
        items.push_back(std::move(item));
    }
    return items;
}
}

json setting_issue_result(const Workspace::SettingIssue& issue)
{
    bool truncated = false;
    // A message can be a whole question of OrcaSlicer's (skipped_confirmation).
    json result{{"key", label(issue.key, truncated)}, {"code", issue.code}, {"message", text(issue.message, truncated)},
                {"allowed", strings(issue.allowed, truncated)}, {"suggestions", strings(issue.suggestions, truncated)}};
    if (issue.min) result["min"] = *issue.min;
    if (issue.max) result["max"] = *issue.max;
    result["truncated"] = truncated;
    return result;
}

json settings_search_result(const Workspace::SettingsSearchResult& search, Workspace::SettingsScope scope,
                            const Workspace::WorkspaceSnapshot& snapshot)
{
    bool truncated = search.truncated;
    auto result = settings_context(scope, search.preset, snapshot, truncated);
    result["items"] = json::array();
    for (const auto& def : search.items) {
        if (result["items"].size() == 25) { truncated = true; break; }
        bool item_truncated = false;
        json item{{"key", def.key}, {"type", def.type}, {"label", label(def.label, item_truncated)},
            {"category", label(def.category, item_truncated)}, {"description", label(def.description, item_truncated)},
            {"unit", label(def.unit, item_truncated)}, {"writable", def.writable},
            {"enumValues", strings(def.enum_values, item_truncated)}, {"enumLabels", strings(def.enum_labels, item_truncated)}};
        if (def.min) item["min"] = *def.min;
        if (def.max) item["max"] = *def.max;
        item["truncated"] = item_truncated;
        truncated = truncated || item_truncated;
        result["items"].push_back(std::move(item));
    }
    result["nextCursor"] = search.next_cursor;
    result["truncated"] = truncated;
    return result;
}

json settings_read_result(const Workspace::SettingsReadResult& read, Workspace::SettingsScope scope,
                          const Workspace::WorkspaceSnapshot& snapshot)
{
    bool truncated = false;
    auto result = settings_context(scope, read.preset, snapshot, truncated);
    result["items"] = json::array();
    for (const auto& value : read.items) {
        if (result["items"].size() == 32) { truncated = true; break; }
        // Canonical values must remain round-trippable; only presentation text
        // is shortened. The read count and transport request bounds cap calls.
        result["items"].push_back({{"key", value.key}, {"value", value.value}, {"type", value.definition.type},
            {"label", label(value.definition.label, truncated)}, {"unit", label(value.definition.unit, truncated)},
            {"differsFromPreset", value.differs_from_preset}, {"differsFromSystem", value.differs_from_system},
            {"writable", value.definition.writable}});
        if (value.overridden)
            result["items"].back()["overridden"] = *value.overridden;
    }
    result["unknownKeys"] = issues_result(read.issues, truncated);
    result["truncated"] = truncated;
    return result;
}

json settings_preview_result(const Workspace::SettingsPreview& preview, Workspace::SettingsScope scope,
                             const Workspace::WorkspaceSnapshot& snapshot)
{
    bool truncated = false;
    auto result = settings_context(scope, preview.preset, snapshot, truncated);
    result["valid"] = preview.valid;
    result["changes"] = changes_result(preview.changes, truncated);
    result["dependencies"] = changes_result(preview.dependencies, truncated);
    result["issues"] = issues_result(preview.issues, truncated);
    result["warnings"] = issues_result(preview.warnings, truncated);
    result["truncated"] = truncated;
    return result;
}

json settings_apply_result(const Workspace::SettingsPreview& applied, Workspace::SettingsScope scope,
                           const Workspace::WorkspaceSnapshot& snapshot, bool changed)
{
    bool truncated = false;
    auto result = settings_context(scope, applied.preset, snapshot, truncated);
    auto changes = applied.changes;
    changes.insert(changes.end(), applied.dependencies.begin(), applied.dependencies.end());
    result["applied"] = changed;
    result["changes"] = changes_result(changes, truncated);
    result["normalized"] = json::array();
    for (const auto& issue : applied.warnings)
        if (issue.code == "normalized") {
            if (result["normalized"].size() == kToolListLimit) { truncated = true; break; }
            result["normalized"].push_back(issue.key);
        }
    result["savedAs"] = label(applied.saved_as, truncated);
    result["projectUndo"] = scope == Workspace::SettingsScope::Object;
    result["truncated"] = truncated;
    return result;
}

json plan_section_result(const PlanRecord& plan)
{
    bool truncated = false;
    json decisions = json::array();
    for (const PlanDecision& decision : plan.decisions) {
        if (decisions.size() == 16) { truncated = true; break; }
        decisions.push_back({{"topic", label(decision.topic, truncated)},
                             {"statement", text(decision.statement, truncated)},
                             {"confidence", label(decision.confidence, truncated)},
                             {"alternative", text(decision.alternative, truncated)}});
    }
    const auto lines = [&truncated](const std::vector<std::string>& values) {
        json items = json::array();
        for (const std::string& value : values) {
            if (items.size() == 16) { truncated = true; break; }
            items.push_back(text(value, truncated));
        }
        return items;
    };
    return {{"headline", text(plan.headline, truncated)}, {"decisions", std::move(decisions)},
            {"unverified", lines(plan.assumptions)}, {"risks", lines(plan.risks)},
            {"updatedAt", plan.updated_at}, {"validity", plan.validity},
            {"invalidatedBy", plan.invalidated_by}, {"truncated", truncated}};
}

json setup_in_force(const Workspace::WorkspaceSnapshot& snapshot)
{
    json setup = json::object();
    const auto put = [&setup](const char* key, const std::string& value) {
        if (!value.empty())
            setup[key] = value;
    };
    put("printerPreset", snapshot.setup.printer_preset);
    put("filamentPreset", snapshot.setup.filament_preset);
    put("processPreset", snapshot.setup.process_preset);
    for (const Workspace::WorkspacePlate& plate : snapshot.plates)
        if (plate.active)
            put("plateType", plate.bed_type);
    return setup;
}

namespace {
const Workspace::PrinterDevice* selected_device(const std::vector<Workspace::PrinterDevice>& devices)
{
    const auto found = std::find_if(devices.begin(), devices.end(), [](const auto& device) { return device.selected; });
    return found == devices.end() ? nullptr : &*found;
}
} // namespace

std::string printer_fact_key(const Workspace::ConfiguredPrinter& configured,
                             const std::vector<Workspace::PrinterDevice>& devices)
{
    const Workspace::PrinterDevice* device = selected_device(devices);
    return device != nullptr ? "device:" + device->id : "preset:" + configured.preset;
}

json setup_substitutions_result(const std::vector<Workspace::SetupSubstitution>& substitutions)
{
    bool truncated = false;
    json result = json::array();
    for (const auto& substitution : substitutions)
        if (result.size() < 32)
            result.push_back({{"kind", substitution.kind}, {"from", label(substitution.from, truncated)},
                              {"reason", label(substitution.reason, truncated)}});
    return result;
}

json setup_edits_result(const std::vector<Workspace::UnsavedEdits>& edits)
{
    bool truncated = false;
    json result = json::array();
    for (const auto& edit : edits)
        result.push_back({{"kind", edit.kind}, {"preset", label(edit.preset, truncated)}, {"count", edit.count}});
    return result;
}

json added_filaments_result(const std::vector<std::string>& names)
{
    bool truncated = false;
    json result = json::array();
    for (const std::string& name : names)
        if (result.size() < 16) result.push_back(label(name, truncated));
    return result;
}

json printer_setup_preview_result(const Workspace::PrinterSetupPreview& preview, const json& mismatches,
                                  const Workspace::WorkspaceSnapshot& snapshot)
{
    bool truncated = false;
    json issues = json::array(), filaments = json::array(), colours = json::array();
    for (const auto& issue : preview.issues)
        if (issues.size() < 32) issues.push_back({{"code", issue.code}, {"message", label(issue.message, truncated)}});
    for (const auto& filament : preview.resulting.filaments)
        if (filaments.size() < 16) {
            filaments.push_back(label(filament.preset, truncated));
            colours.push_back(filament.colour);
        }
    return {{"valid", preview.valid}, {"issues", std::move(issues)},
            {"resulting", {{"printerPreset", label(preview.resulting.preset, truncated)},
                           {"plateType", preview.resulting.plate_type},
                           {"processPreset", label(preview.process_preset, truncated)},
                           {"filamentPresets", std::move(filaments)}, {"filamentColours", std::move(colours)}}},
            {"addedSlots", preview.added_slots},
            {"substituted", setup_substitutions_result(preview.substitutions)},
            {"unsavedEdits", setup_edits_result(preview.unsaved_edits)},
            {"addedFilaments", added_filaments_result(preview.added_filaments)},
            {"mismatches", mismatches},
            {"sessionId", std::to_string(snapshot.session.value())}, {"revision", snapshot.revision}};
}

json printer_device_result(const Workspace::PrinterDevice& device)
{
    bool truncated = false;
    json entry{{"id", device.id}, {"name", label(device.name, truncated)}, {"model", device.model},
               {"connection", device.connection}, {"materials", json::array()}};
    if (!device.activity.empty()) entry["activity"] = device.activity;
    if (!device.klipper_message.empty()) entry["klipperMessage"] = label(device.klipper_message, truncated);
    for (const std::string& material : device.materials)
        if (entry["materials"].size() < 16) entry["materials"].push_back(label(material, truncated));
    // Beside materials, entry for entry, once any spool says its colour.
    if (std::any_of(device.material_colours.begin(), device.material_colours.end(), [](const std::string& c) { return !c.empty(); })) {
        json colours = json::array();
        for (std::size_t index = 0; index < entry["materials"].size(); ++index)
            colours.push_back(index < device.material_colours.size() ? device.material_colours[index] : std::string());
        entry["materialColours"] = std::move(colours);
    }
    // Absent, not zero: a nozzle of zero would be a claim the device never made.
    if (device.nozzle_diameter) entry["nozzleDiameter"] = *device.nozzle_diameter;
    if (device.observed_at_ms)
        entry["observedAt"] = Workspace::utc_timestamp(std::chrono::system_clock::time_point(
            std::chrono::milliseconds(*device.observed_at_ms)));
    return entry;
}

json printer_section_result(const Workspace::ConfiguredPrinter& configured,
                            const std::vector<Workspace::PrinterDevice>& devices,
                            const std::vector<Workspace::PrinterFact>& facts)
{
    bool truncated = false;
    json filaments = json::array();
    for (const auto& filament : configured.filaments)
        if (filaments.size() < 16)
        {
            json entry{{"preset", label(filament.preset, truncated)}, {"material", filament.material}};
            if (!filament.colour.empty()) entry["colour"] = filament.colour;
            filaments.push_back(std::move(entry));
        }
    json result{{"configured", {{"preset", label(configured.preset, truncated)}, {"model", configured.model},
                                {"nozzleDiameters", configured.nozzle_diameters}, {"plateType", configured.plate_type},
                                {"filaments", std::move(filaments)}}},
                // No printer Orca talks to reports which plate is on the bed.
                {"plateObservable", false}, {"factKey", printer_fact_key(configured, devices)}};

    json confirmed = json::array(), mismatches = json::array();
    const auto mismatch = [&mismatches](const char* what, const std::string& configured_value,
                                        const std::string& observed_value, const char* source) {
        if (mismatches.size() < 16)
            mismatches.push_back({{"what", what}, {"configured", configured_value}, {"observed", observed_value}, {"source", source}});
    };
    for (const auto& fact : facts) {
        if (confirmed.size() == 16) break;
        confirmed.push_back({{"fact", fact.fact}, {"value", label(fact.value, truncated)},
                             {"confirmedAt", fact.confirmed_at}, {"expiresAt", fact.expires_at}});
        if (fact.fact == "plate" && !configured.plate_type.empty() &&
            Workspace::ascii_lower(fact.value) != Workspace::ascii_lower(configured.plate_type))
            mismatch("plate", configured.plate_type, fact.value, "user_confirmed");
    }
    result["confirmedFacts"] = std::move(confirmed);

    if (const Workspace::PrinterDevice* device = selected_device(devices)) {
        json observed = printer_device_result(*device);
        if (device->progress_percent) observed["progressPercent"] = *device->progress_percent;
        if (!device->job.empty()) observed["job"] = label(device->job, truncated);
        if (device->nozzle_temperature) observed["nozzleTemperature"] = *device->nozzle_temperature;
        if (device->bed_temperature) observed["bedTemperature"] = *device->bed_temperature;
        result["observed"] = std::move(observed);

        // A model the printer did not report is the app's own copy of some
        // preset's, so it says nothing about the machine.
        if (device->model_reported && !configured.model.empty() && !device->model.empty() && configured.model != device->model)
            mismatch("model", configured.model, device->model, "device");
        if (device->nozzle_diameter && !configured.nozzle_diameters.empty() &&
            std::abs(*device->nozzle_diameter - configured.nozzle_diameters.front()) > 1e-3) {
            // JSON's own number text: "0.4" in every language, where
            // snprintf would write the person's "0,4".
            mismatch("nozzle", json(configured.nozzle_diameters.front()).dump(), json(*device->nozzle_diameter).dump(), "device");
        }
        // A loaded material is enough: which slot feeds which filament is the
        // slicer's mapping, decided at print time.
        std::vector<std::string> loaded;
        for (const auto& type : device->material_types)
            if (!type.empty()) loaded.push_back(Workspace::ascii_lower(type));
        if (!loaded.empty())
            for (const auto& filament : configured.filaments)
                if (!filament.material.empty() &&
                    std::find(loaded.begin(), loaded.end(), Workspace::ascii_lower(filament.material)) == loaded.end()) {
                    std::string observed_text;
                    for (const auto& type : device->material_types)
                        if (!type.empty()) observed_text += (observed_text.empty() ? "" : ", ") + type;
                    mismatch("filament", filament.material, observed_text, "device");
                }
    }
    result["mismatches"] = std::move(mismatches);
    result["truncated"]  = truncated;
    return result;
}

namespace {
// Only what the file states; every value came from it.
json project_details_fields(const Workspace::ProjectDetails& details, bool& truncated)
{
    json fields = json::object();
    const auto field = [&](const char* name, const std::string& value) {
        if (!value.empty())
            fields[name] = {{"value", bounded(value, 4096, truncated)}, {"provenance", "project_file"}};
    };
    field("title", details.title);
    field("designer", details.designer);
    field("description", details.description);
    field("license", details.license);
    field("copyright", details.copyright);
    field("origin", details.origin);
    field("profileTitle", details.profile_title);
    field("profileDescription", details.profile_description);
    return fields;
}

json project_attachments(const Workspace::ProjectDetails& details, bool& truncated)
{
    json attachments = json::array();
    for (const auto& attachment : details.attachments)
        attachments.push_back({{"attachmentId", label(attachment.id, truncated)}, {"folder", attachment.folder},
                               {"bytes", attachment.bytes}});
    return {{"items", std::move(attachments)}, {"truncated", details.attachments_truncated}};
}

constexpr std::size_t kReportedMessageLimit = 32;
} // namespace

json project_section_result(const Workspace::WorkspaceSnapshot& snapshot, const Workspace::ProjectDetails& details)
{
    bool truncated = false;
    json fields      = project_details_fields(details, truncated);
    json attachments = project_attachments(details, truncated);
    return {{"name", label(snapshot.setup.project_name, truncated)}, {"path", snapshot.setup.project_path},
            {"dirty", snapshot.setup.project_dirty}, {"presetsDirty", snapshot.setup.presets_dirty},
            {"details", std::move(fields)}, {"attachments", std::move(attachments)},
            {"backupCurrent", details.backup_current}, {"truncated", truncated}};
}

namespace {
// Adds one thing the app said, unless the list is full or already says it:
// Orca repeats some notices while one load runs (the plate boundary error
// comes two or three times); once says it.
void add_message_row(json& items, const Workspace::OrcaMessage& message, bool& truncated)
{
    if (items.size() == kReportedMessageLimit) {
        truncated = true;
        return;
    }
    json row{{"source", message.source}, {"title", label(message.title, truncated)},
             {"text", bounded(message.text, 4000, truncated)}, {"buttons", message.buttons},
             {"answer", message.answer}};
    if (!message.recognized)
        row["recognized"] = false;
    if (std::find(items.begin(), items.end(), row) == items.end())
        items.push_back(std::move(row));
}
} // namespace

json orca_messages_result(const Workspace::LoadReport& report)
{
    bool truncated = false;
    json items = json::array();
    for (const Workspace::FileLoadRecord& load : report.loads)
        for (const Workspace::OrcaMessage& message : load.messages)
            add_message_row(items, message, truncated);
    return {{"items", std::move(items)}, {"truncated", truncated}};
}

json app_dialogs_result(const std::vector<Workspace::OrcaMessage>& messages)
{
    bool truncated = false;
    json items = json::array();
    for (const Workspace::OrcaMessage& message : messages)
        add_message_row(items, message, truncated);
    return {{"items", std::move(items)}, {"truncated", truncated}};
}

namespace {
json selected_load_setup_result(const Workspace::LoadSelectedSetup& setup, bool& truncated)
{
    return {{"printerPreset", label(setup.printer_preset, truncated)},
            {"filamentPreset", label(setup.filament_preset, truncated)},
            {"processPreset", label(setup.process_preset, truncated)},
            {"printerOrigin", setup.printer_origin}, {"filamentOrigin", setup.filament_origin},
            {"processOrigin", setup.process_origin}, {"materialType", setup.material_type}};
}

// Width, depth and height, to a tenth of a millimetre.
json bed_mm(const Workspace::BedSize& bed)
{
    const auto round = [](double x) { return std::round(x * 10.0) / 10.0; };
    return json::array({round(bed.width), round(bed.depth), round(bed.height)});
}

void add_loaded_object_facts(const Workspace::LoadedObjectFacts& facts, json& row, bool& truncated)
{
    row["placedOnBed"]     = facts.placed_on_bed;
    row["fitsSelectedBed"] = facts.fits_selected_bed;
    json fits = json::array();
    for (const std::string& name : facts.fits_setup_printers)
        if (fits.size() < 32)
            fits.push_back(label(name, truncated));
    row["fitsSetupPrinters"] = std::move(fits);
    json mesh{{"triangles", facts.triangles}, {"shells", facts.shells}, {"openEdges", facts.open_edges},
              {"repairedErrors", facts.repaired_errors}};
    if (!facts.units_suspicion.empty())
        mesh["unitsSuspicion"] = facts.units_suspicion;
    row["mesh"] = std::move(mesh);
    if (!facts.customizations.empty())
        row["customized"] = facts.customizations;
}

// Only what the file states; every value came from it.
json loaded_file_facts_result(const Workspace::LoadedFileFacts& facts, bool& truncated)
{
    json result{{"file", label(facts.file, truncated)}};
    if (!facts.application.empty())
        result["application"] = label(facts.application, truncated);
    if (!facts.printer_model.empty() || facts.nozzle_mm > 0) {
        json made_for = json::object();
        if (!facts.printer_model.empty())
            made_for["printerModel"] = label(facts.printer_model, truncated);
        if (facts.nozzle_mm > 0)
            made_for["nozzleMm"] = facts.nozzle_mm;
        result["madeFor"] = std::move(made_for);
    }
    json filaments = json::array();
    for (const auto& filament : facts.filaments)
        if (filaments.size() < 32)
            filaments.push_back({{"type", label(filament.type, truncated)}, {"colour", label(filament.colour, truncated)}});
    if (!filaments.empty())
        result["filaments"] = std::move(filaments);
    return result;
}

json selected_setup_change(const Workspace::LoadSelectedSetup& before,
                           const Workspace::LoadSelectedSetup& after, bool& truncated)
{
    json change = json::object();
    if (before.printer_preset != after.printer_preset)
        change["printerPreset"] = {{"from", label(before.printer_preset, truncated)},
                                   {"to", label(after.printer_preset, truncated)}};
    if (before.filament_preset != after.filament_preset)
        change["filamentPreset"] = {{"from", label(before.filament_preset, truncated)},
                                    {"to", label(after.filament_preset, truncated)}};
    if (before.process_preset != after.process_preset)
        change["processPreset"] = {{"from", label(before.process_preset, truncated)},
                                   {"to", label(after.process_preset, truncated)}};
    return change;
}

} // namespace

json load_report_result(const Workspace::LoadReport& report)
{
    bool truncated = false;
    json loads = json::array();
    for (const Workspace::FileLoadRecord& load : report.loads) {
        // A tool's safety net records what Orca asked outside any load.
        if (load.files.empty())
            continue;
        json files = json::array();
        for (const std::string& file : load.files)
            files.push_back(bounded(file, 1024, truncated));
        loads.push_back({{"files", std::move(files)}, {"withSettings", load.with_settings}});
    }
    json result{{"startedBy", report.started_by_agent ? "agent" : "user"},
                {"projectOpened", report.project_opened},
                {"uiLanguage", report.ui_language},
                {"loads", std::move(loads)},
                {"messages", orca_messages_result(report)},
                {"objects", objects_section_result(report.objects)}};
    json setup_printers = json::array();
    for (const Workspace::LoadSetupPrinter& printer : report.setup_printers) {
        if (setup_printers.size() == 32) {
            truncated = true;
            break;
        }
        json row{{"name", label(printer.name, truncated)}, {"model", label(printer.model, truncated)},
                 {"nozzleMm", printer.nozzle_mm}};
        if (printer.bed.width > 0)
            row["bedMm"] = bed_mm(printer.bed);
        setup_printers.push_back(std::move(row));
    }
    result["setupPrinters"] = std::move(setup_printers);
    if (report.selected_bed.width > 0)
        result["selectedPrinterBedMm"] = bed_mm(report.selected_bed);
    // The app's own checks of each loaded object, beside its row.
    for (json& row : result["objects"]["items"])
        for (const Workspace::LoadedObjectFacts& facts : report.object_facts)
            if (row["objectId"] == std::to_string(facts.id.value()))
                add_loaded_object_facts(facts, row, truncated);
    json file_facts = json::array();
    for (const Workspace::LoadedFileFacts& facts : report.file_facts)
        file_facts.push_back(loaded_file_facts_result(facts, truncated));
    if (!file_facts.empty())
        result["fileFacts"] = std::move(file_facts);
    result["setupPrintersTruncated"] = report.setup_printers.size() > 32;
    if (!report.connected_printer.empty())
        result["connectedPrinter"] = label(report.connected_printer, truncated);
    const bool settings_applied = std::any_of(report.loads.begin(), report.loads.end(),
                                             [](const Workspace::FileLoadRecord& load) { return load.settings_applied; });
    const bool is_3mf = std::any_of(report.loads.begin(), report.loads.end(), [](const Workspace::FileLoadRecord& load) {
        return std::any_of(load.files.begin(), load.files.end(), [](const std::string& file) {
            if (file.size() < 4) return false;
            std::string extension = file.substr(file.size() - 4);
            std::transform(extension.begin(), extension.end(), extension.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            return extension == ".3mf";
        });
    });
    result["loadFacts"] = {{"settingsOutcome", settings_applied ? "applied" :
                                                  is_3mf ? (report.objects.empty() ? "not_applied" : "geometry_only") :
                                                           "not_applicable"},
                           {"selectedSetupBefore", selected_load_setup_result(report.selected_setup_before, truncated)},
                           {"selectedSetupAfter", selected_load_setup_result(report.selected_setup_after, truncated)},
                           {"selectedSetupChange", selected_setup_change(report.selected_setup_before,
                                                                           report.selected_setup_after, truncated)}};
    result["objects"]["truncated"] = result["objects"]["truncated"].get<bool>() || report.objects_truncated;
    if (!report.project_path.empty())
        result["projectPath"] = report.project_path;
    if (report.project_opened) {
        result["details"]     = project_details_fields(report.details, truncated);
        result["attachments"] = project_attachments(report.details, truncated);
    }
    result["truncated"] = truncated;
    return result;
}

namespace {
json vector3(const Workspace::Vec3& value)
{
    // Tenths of a micron: enough for any printer, and stable in a transcript.
    // `+ 0.0` turns a rounded -0 into 0.
    const auto round = [](double x) { return std::round(x * 10000.0) / 10000.0 + 0.0; };
    return json::array({round(value[0]), round(value[1]), round(value[2])});
}
} // namespace

json objects_section_result(const std::vector<Workspace::ObjectDetails>& objects)
{
    bool truncated = false;
    json items = json::array();
    for (const auto& object : objects) {
        if (items.size() == kToolListLimit) { truncated = true; break; }
        json plates = json::array();
        for (const auto& plate : object.plates) plates.push_back(std::to_string(plate.value()));
        json row{{"objectId", std::to_string(object.id.value())}, {"name", label(object.name, truncated)},
                 {"plateIds", std::move(plates)}, {"instanceCount", object.instances}, {"partCount", object.parts},
                 {"modifierCount", object.modifiers}, {"negativePartCount", object.negative_parts},
                 {"supportVolumeCount", object.support_volumes}, {"printable", object.printable},
                 {"sizeMm", vector3(object.size)}, {"overrideCount", object.overrides}};
        if (object.extruder > 0) row["extruder"] = object.extruder;
        if (!object.printable) row["printableInstanceCount"] = object.printable_instances;
        items.push_back(std::move(row));
    }
    return {{"items", std::move(items)}, {"truncated", truncated}};
}

json region_result(const Workspace::RegionRecord& record, const Workspace::RegionStatus* status)
{
    bool truncated = false;
    json artifacts = json::array();
    for (const Workspace::RegionArtifact& artifact : record.artifacts)
        if (artifacts.size() < 8)
            artifacts.push_back(text(Workspace::region_artifact_words(artifact), truncated));
    json result{{"regionId", record.id}, {"kind", record.kind}, {"label", text(record.label, truncated)},
                {"geometry", record.geometry.type}, {"artifacts", std::move(artifacts)}};
    if (status) {
        if (status->object)
            result["objectId"] = std::to_string(status->object->value());
        result["bindingLost"]      = status->binding_lost;
        result["artifactsMissing"] = status->artifacts_missing;
    } else {
        result["objectId"] = std::to_string(record.object);
    }
    return result;
}

json object_analysis_result(Workspace::ObjectId id, const Workspace::ObjectAnalysis& analysis,
                            const Workspace::WorkspaceSnapshot& snapshot)
{
    json result{{"objectId", std::to_string(id.value())}, {"sessionId", std::to_string(snapshot.session.value())},
                {"revision", snapshot.revision}};
    if (analysis.mesh) {
        const auto& mesh = *analysis.mesh;
        result["mesh"] = {{"sizeMm", vector3(mesh.size)}, {"volumeMm3", std::round(mesh.volume * 100.0) / 100.0},
                          {"facets", mesh.facets}, {"parts", mesh.parts}, {"openEdges", mesh.open_edges},
                          {"repaired", {{"edgesFixed", mesh.edges_fixed}, {"degenerateFacets", mesh.degenerate_facets},
                                        {"facetsRemoved", mesh.facets_removed}, {"facetsReversed", mesh.facets_reversed},
                                        {"backwardsEdges", mesh.backwards_edges}}},
                          {"unitsSuspicion", mesh.units_suspicion.empty() ? "none" : mesh.units_suspicion},
                          {"partList", json::array()}};
        bool truncated = false;
        for (const auto& part : mesh.part_list)
            result["mesh"]["partList"].push_back({{"partId", std::to_string(part.id)}, {"name", label(part.name, truncated)},
                                                  {"kind", part.kind}, {"facets", part.facets}});
    }
    if (analysis.features) {
        json faces = json::array(), holes = json::array();
        for (const auto& face : analysis.features->faces)
            faces.push_back({{"handle", face.handle}, {"areaMm2", std::round(face.area * 100.0) / 100.0},
                             {"sizeMm", json::array({std::round(face.size[0] * 100.0) / 100.0, std::round(face.size[1] * 100.0) / 100.0})},
                             {"normal", vector3(face.normal)}, {"center", vector3(face.center)}});
        for (const auto& hole : analysis.features->holes)
            holes.push_back({{"handle", hole.handle}, {"diameterMm", std::round(hole.diameter * 10000.0) / 10000.0},
                             {"center", vector3(hole.center)}, {"axis", vector3(hole.axis)}});
        result["features"] = {{"faces", std::move(faces)}, {"holes", std::move(holes)}, {"truncated", analysis.features->truncated}};
    }
    if (analysis.fit) {
        json instances = json::array(), overlaps = json::array(), duplicates = json::array();
        for (const auto& instance : analysis.fit->instances) {
            json row{{"instance", instance.instance}, {"inside", instance.inside}};
            if (instance.plate) row["plateId"] = std::to_string(instance.plate->value());
            instances.push_back(std::move(row));
        }
        for (const auto& other : analysis.fit->overlaps) overlaps.push_back(std::to_string(other.value()));
        for (const auto& other : analysis.fit->likely_duplicates) duplicates.push_back(std::to_string(other.value()));
        result["fit"] = {{"instances", std::move(instances)}, {"overlaps", std::move(overlaps)},
                         {"likelyDuplicates", std::move(duplicates)}, {"truncated", analysis.fit->truncated}};
    }
    if (analysis.orientations) {
        json options = json::array();
        for (const auto& option : *analysis.orientations)
            options.push_back({{"up", vector3(option.up)}, {"unprintability", std::round(option.unprintability * 1000.0) / 1000.0},
                               {"overhangArea", std::round(option.overhang * 100.0) / 100.0},
                               {"bedContactMm2", std::round(option.bed_contact * 100.0) / 100.0},
                               {"facesDown", option.faces_down}});
        result["orientations"] = std::move(options);
    }
    if (analysis.measurement) {
        const auto& measured = *analysis.measurement;
        json row = json::object();
        if (measured.distance) row["distanceMm"] = std::round(*measured.distance * 10000.0) / 10000.0;
        if (measured.plane_distance) row["planeDistanceMm"] = std::round(*measured.plane_distance * 10000.0) / 10000.0;
        if (measured.angle) row["angleDegrees"] = std::round(*measured.angle * 1000.0) / 1000.0;
        if (measured.delta) row["deltaMm"] = vector3(*measured.delta);
        result["measurement"] = std::move(row);
    }
    return result;
}

json calibration_steps_result(const Workspace::CalibrationSteps& steps)
{
    json result{{"test", steps.test}, {"start", steps.start}, {"end", steps.end}, {"step", steps.step}};
    if (!steps.method.empty())
        result["method"] = steps.method;
    return result;
}

json slice_failure_result(const Workspace::SliceFailure& failure, bool full)
{
    bool truncated = false;
    json result{{"kind", Workspace::slice_failure_kind_name(failure.kind)}, {"severity", failure.severity},
                {"message", text(failure.message, truncated)}};
    if (!failure.setting.empty()) result["setting"] = failure.setting;
    if (failure.object) result["objectId"] = std::to_string(failure.object->value());
    if (full) {
        if (!failure.code.empty()) result["code"] = failure.code;
        if (!failure.object_name.empty()) result["objectName"] = label(failure.object_name, truncated);
    }
    if (truncated) result["truncated"] = true;
    return result;
}

json slice_warnings_result(const Workspace::SliceWarnings& warnings)
{
    bool truncated = false;
    json result{{"count", warnings.count}, {"severity", warnings.severity}, {"message", text(warnings.message, truncated)}};
    if (!warnings.setting.empty()) result["setting"] = warnings.setting;
    if (warnings.object) result["objectId"] = std::to_string(warnings.object->value());
    if (!warnings.object_name.empty()) result["objectName"] = label(warnings.object_name, truncated);
    if (warnings.ignored != 0) result["ignored"] = warnings.ignored;
    if (truncated) result["truncated"] = true;
    return result;
}

json slicing_section_result(const Workspace::WorkspaceSnapshot& snapshot, const std::string& handle)
{
    bool truncated = false;
    json plates = json::array();
    for (const auto& plate : snapshot.plates) {
        if (plates.size() == 16) { truncated = true; break; }
        const char* status = !plate.estimate ? "none" :
            plate.estimate_status == Workspace::EstimateStatus::Current ? "current" :
            plate.estimate_status == Workspace::EstimateStatus::Recomputing ? "recomputing" : "stale";
        json entry{{"plateId", std::to_string(plate.id.value())}, {"name", label(plate.name, truncated)},
                   {"sliced", plate.sliced}, {"estimateStatus", status},
                   {"invalidatedBy", label(plate.invalidated_by, truncated)}};
        if (plate.slice_failure) entry["sliceFailure"] = slice_failure_result(*plate.slice_failure);
        if (plate.slice_warnings) entry["sliceWarnings"] = slice_warnings_result(*plate.slice_warnings);
        if (plate.calibration) entry["calibration"] = calibration_steps_result(*plate.calibration);
        plates.push_back(std::move(entry));
    }
    json jobs = json::array();
    for (const auto& job : snapshot.jobs) {
        json not_placed = json::array();
        for (const auto& object : job.not_placed)
            if (not_placed.size() < kToolListLimit) not_placed.push_back(std::to_string(object.value()));
        jobs.push_back({{"handle", job.handle}, {"kind", job.kind}, {"state", job.state}, {"notPlaced", std::move(not_placed)}});
    }
    json result{{"running", snapshot.slicing.running}, {"plates", std::move(plates)}, {"jobs", std::move(jobs)},
                {"truncated", truncated}};
    if (snapshot.slicing.plate) result["plateId"] = std::to_string(snapshot.slicing.plate->value());
    if (snapshot.slicing.percent) result["percent"] = *snapshot.slicing.percent;
    if (!handle.empty()) result["handle"] = handle;
    return result;
}

json workspace_inspection(const Workspace::WorkspaceSnapshot& snapshot, InspectSections sections)
{
    bool truncated = false;
    if (!sections.summary)
        return {{"sessionId", std::to_string(snapshot.session.value())}, {"revision", snapshot.revision},
                {"truncated", truncated}};
    json plates = json::array(), selected = json::array();
    std::size_t object_count = 0, returned_objects = 0;
    for (const auto& plate : snapshot.plates) {
        object_count += plate.objects.size();
        if (plates.size() == 16) { truncated = true; continue; }
        bool objects_truncated = false;
        json objects = json::array();
        for (const auto& object : plate.objects) {
            if (returned_objects == kToolListLimit) { objects_truncated = true; break; }
            ++returned_objects;
            objects.push_back({{"objectId", std::to_string(object.id.value())},
                               {"name", label(object.name, objects_truncated)}, {"instanceCount", object.instances.size()}});
        }
        plates.push_back({{"plateId", std::to_string(plate.id.value())}, {"name", label(plate.name, truncated)},
                          {"active", plate.active}, {"sliced", plate.sliced},
                          {"objectCount", plate.objects.size()},
                          {"objects", {{"items", std::move(objects)}, {"truncated", objects_truncated}}}});
        truncated = truncated || objects_truncated;
    }
    for (auto id : snapshot.selected_objects) {
        if (selected.size() == kToolListLimit) break;
        selected.push_back(std::to_string(id.value()));
    }
    const bool selection_truncated = snapshot.selected_objects.size() > selected.size();
    const char* status = snapshot.selection_status == Workspace::SelectionStatus::Objects ? "objects" :
                         snapshot.selection_status == Workspace::SelectionStatus::Unsupported ? "unsupported" : "none";
    json result{{"sessionId", std::to_string(snapshot.session.value())}, {"revision", snapshot.revision},
                 {"projectName", label(snapshot.setup.project_name, truncated)}, {"projectDirty", snapshot.setup.project_dirty},
                 {"printerPreset", label(snapshot.setup.printer_preset, truncated)},
                 {"filamentPreset", label(snapshot.setup.filament_preset, truncated)},
                 {"activePlateId", snapshot.active_plate ? std::to_string(snapshot.active_plate->value()) : ""},
                 {"plateCount", snapshot.plates.size()}, {"objectCount", object_count},
                 {"plates", {{"items", std::move(plates)}, {"truncated", snapshot.plates.size() > 16}}},
                 {"selection", {{"status", status}, {"items", std::move(selected)}, {"truncated", selection_truncated}}},
                 {"history", {{"canUndo", snapshot.can_undo}, {"canRedo", snapshot.can_redo}}}};
    result["truncated"] = truncated || selection_truncated;
    return result;
}

json slice_report_result(const Workspace::SliceReport& report, Workspace::PlateId plate,
                         const Workspace::WorkspaceSnapshot& snapshot, SliceReportSections sections)
{
    json result{{"valid", report.valid}, {"plateId", std::to_string(plate.value())},
                {"sessionId", std::to_string(snapshot.session.value())}, {"revision", snapshot.revision}};
    // A plate with no current slice has nothing to report, and saying so is the
    // answer: an empty summary of zeros would read as a print that costs
    // nothing and takes no time.
    if (!report.valid) {
        // Why it is not sliced, when its last slice was refused or failed.
        for (const auto& candidate : snapshot.plates)
            if (candidate.id == plate && candidate.slice_failure)
                result["sliceFailure"] = slice_failure_result(*candidate.slice_failure, true);
        return result;
    }

    if (sections.summary) {
        json filaments = json::array();
        for (const auto& use : report.filaments) {
            if (filaments.size() == 16) break;
            filaments.push_back({{"extruder", use.extruder}, {"lengthMm", use.length_mm}, {"grams", use.grams},
                                 {"cost", use.cost}, {"hasCost", use.has_cost}});
        }
        result["summary"] = {{"printTimeSeconds", report.print_time_seconds},
                             {"prepareTimeSeconds", report.prepare_time_seconds},
                             {"totalGrams", report.total_grams}, {"totalCost", report.total_cost},
                             {"hasCost", report.has_cost}, {"filaments", std::move(filaments)}};
    }

    if (sections.findings) {
        bool truncated = false;
        json items = json::array();
        // Critical first: a report read at a bound should lose the mildest
        // findings, never the ones that stop the print.
        std::vector<const Workspace::SliceFinding*> ordered;
        for (const auto& finding : report.findings) ordered.push_back(&finding);
        std::stable_partition(ordered.begin(), ordered.end(),
                              [](const Workspace::SliceFinding* finding) { return finding->critical; });
        for (const auto* finding : ordered) {
            if (items.size() == 32) { truncated = true; break; }
            json item{{"code", label(finding->code, truncated)}, {"message", text(finding->message, truncated)},
                      {"critical", finding->critical}, {"object", label(finding->object, truncated)}};
            if (!finding->applies_when.empty()) item["appliesWhen"] = finding->applies_when;
            items.push_back(std::move(item));
        }
        result["findings"] = {{"items", std::move(items)}, {"conflict", text(report.conflict, truncated)},
                              {"toolpathOutsideBed", report.toolpath_outside}, {"truncated", truncated}};
        if (report.print_blocked) result["findings"]["printBlocked"] = true;
    }

    if (sections.material) {
        double purged = 0.0, tower = 0.0, support = 0.0;
        for (const auto& use : report.filaments) {
            purged += use.flushed_mm3;
            tower += use.tower_mm3;
            support += use.support_mm3;
        }
        result["material"] = {{"filamentChanges", report.filament_changes}, {"extruderChanges", report.extruder_changes},
                              {"purgedMm3", purged}, {"primeTowerMm3", tower}, {"supportMm3", support}};
    }

    const auto id_text = [](const std::optional<Workspace::ObjectId>& id) { return id ? std::to_string(id->value()) : std::string(); };
    const auto hundredth = [](double value) { return std::round(value * 100) / 100 + 0.0; };
    const auto place = [&hundredth](const Workspace::Vec3& at) { return json::array({hundredth(at[0]), hundredth(at[1]), hundredth(at[2])}); };
    if (sections.supports && report.supports) {
        bool truncated = report.supports->truncated;
        json contacts = json::array();
        for (const auto& contact : report.supports->contacts)
            contacts.push_back({{"objectId", id_text(contact.object)}, {"object", label(contact.object_name, truncated)},
                                {"regionId", contact.region_id}, {"target", label(contact.target, truncated)},
                                {"areaMm2", hundredth(contact.area)}, {"layers", contact.layers}, {"at", place(contact.at)}});
        result["supports"] = {{"generated", report.supports->generated}, {"layers", report.supports->layers},
                              {"contacts", std::move(contacts)}, {"truncated", truncated}};
    }
    if (sections.seams && report.seams) {
        bool truncated = false;
        json regions = json::array();
        for (const auto& placement : report.seams->regions)
            regions.push_back({{"regionId", placement.region_id}, {"kind", placement.kind},
                               {"object", label(placement.object_name, truncated)}, {"seams", placement.seams}});
        result["seams"] = {{"count", report.seams->count}, {"regions", std::move(regions)}, {"truncated", truncated}};
    }
    if (sections.first_layer && report.first_layer) {
        bool truncated = false;
        json objects = json::array();
        for (const auto& object : report.first_layer->objects)
            objects.push_back({{"objectId", id_text(object.object)}, {"object", label(object.object_name, truncated)},
                               {"contactAreaMm2", hundredth(object.contact_area)}, {"brim", object.brim}});
        result["firstLayer"] = {{"heightMm", report.first_layer->height}, {"objects", std::move(objects)}, {"truncated", truncated}};
    }
    if (sections.islands && report.islands) {
        bool truncated = report.islands->truncated;
        json items = json::array();
        for (const auto& island : report.islands->items)
            items.push_back({{"objectId", id_text(island.object)}, {"object", label(island.object_name, truncated)},
                             {"zMm", hundredth(island.z)}, {"areaMm2", hundredth(island.area)},
                             {"supported", island.supported}, {"at", place(island.at)}});
        result["islands"] = {{"items", std::move(items)}, {"truncated", truncated}};
    }
    return result;
}

json presets_list_result(const Workspace::PresetListResult& presets, const Workspace::WorkspaceSnapshot& snapshot)
{
    bool truncated = presets.truncated;
    json items     = json::array();
    for (const Workspace::PresetEntry& preset : presets.items)
        items.push_back({{"name", label(preset.name, truncated)}, {"label", label(preset.label, truncated)},
                         {"vendor", label(preset.vendor, truncated)}, {"system", preset.system},
                         {"selected", preset.selected}, {"compatible", preset.compatible},
                         {"setUp", preset.set_up}});
    return {{"items", std::move(items)}, {"total", presets.total}, {"nextCursor", presets.next_cursor},
            {"truncated", truncated}, {"sessionId", std::to_string(snapshot.session.value())},
            {"revision", snapshot.revision}};
}

} // namespace Slic3r::GUI::JusPrin::Agent
