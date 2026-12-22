#pragma once

#include "slic3r/GUI/JusPrin/Workspace/Workspace.hpp"
#include "FakeSettings.hpp"
#include "slic3r/GUI/JusPrin/Workspace/Regions.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>

namespace Slic3r::GUI::JusPrin::Workspace {

class FakeWorkspace final : public IWorkspace
{
public:
    explicit FakeWorkspace(WorkspaceSnapshot initial = {}) : m_session(next_session())
    {
        install_snapshot(std::move(initial));
        remember_ids();
    }

    WorkspaceSnapshot snapshot() const override
    {
        WorkspaceSnapshot result = m_snapshot;
        result.session           = m_session;
        result.revision          = m_changes.revision();
        result.can_undo          = !m_undo.empty();
        result.can_redo          = !m_redo.empty();
        result.setup.process_preset = m_settings_available ? m_process_preset : "";
        result.setup.process_preset_dirty = m_settings.values != m_settings.preset_values;
        result.currency = m_currency;
        if (m_settings_available)
            for (const auto& [key, value] : m_settings.values) {
                const auto preset = m_settings.preset_values.find(key);
                if (preset == m_settings.preset_values.end() || preset->second == value) continue;
                const auto definition = std::find_if(m_settings.definitions.begin(), m_settings.definitions.end(),
                                                     [&key = key](const auto& candidate) { return candidate.key == key; });
                const std::string label = definition == m_settings.definitions.end() ? key : definition->label;
                result.preset_deltas.push_back(
                    {key, label, preset->second, value, "process", m_process_preset,
                     preset->second + " \xE2\x86\x92 " + value, "Fixture page", "Fixture group"});
            }
        for (auto& plate : result.plates)
            if (!plate.sliced) {
                // A fixture may describe an estimate the plate can no longer
                // defend -- recomputing or stale -- but never a current one.
                if (plate.estimate_status == EstimateStatus::Current) plate.estimate.reset();
                // Warnings belong to a current slice, as in the Orca adapter.
                plate.slice_warnings.reset();
                continue;
            } else {
                plate.estimate_status = EstimateStatus::Current;
                plate.invalidated_by.clear();
            }
        return result;
    }

    SettingsSearchResult search_settings(const SettingsQuery& query) const override
    {
        if (!m_settings_available) {
            SettingsSearchResult result;
            result.error = SettingIssue{"", "workspace_unavailable", "No FFF process preset is selected. Ask the person to select one."};
            return result;
        }
        std::vector<std::string> changed;
        for (const auto& [key, value] : m_settings.values)
            if (m_settings.preset_values.at(key) != value) changed.push_back(key);
        return m_settings.search(query, changed);
    }

    SettingsReadResult read_settings(const std::vector<std::string>& keys, const SettingsTarget& target = {}) const override
    {
        if (!m_settings_available) {
            SettingsReadResult result;
            result.error = SettingIssue{"", "workspace_unavailable", "No FFF process preset is selected. Ask the person to select one."};
            return result;
        }
        return m_settings.read(keys, target);
    }

    SettingsPreview preview_settings(const SettingsPatch& patch) const override
    {
        if (m_preview_refuses_without_issue)
            return SettingsPreview{}; // not valid, and no issue says why
        if (!m_settings_available) {
            SettingsPreview result;
            result.issues.push_back({"", "workspace_unavailable", "No FFF process preset is selected. Ask the person to select one."});
            return result;
        }
        return m_settings.preview(patch);
    }

    CommandResult apply_settings(const SettingsPatch& patch, const std::vector<SettingChange>& expected,
                                 SettingsPreview& applied) override
    {
        if (!m_settings_available)
            return CommandResult::failure(WorkspaceError::WorkspaceUnavailable, "No FFF process preset is selected. Ask the person to select one.");
        if (patch.target.object && m_settings.preview(patch).valid)
            save_undo("Change object settings");
        const auto result = m_settings.apply(patch, expected, applied);
        if (result.succeeded()) {
            for (auto& plate : m_snapshot.plates)
                plate.sliced = false;
            // The edits the project records are its process values'.
            if (!FakeSettings::preset_scope(patch.target))
                for (const SettingChange& change : applied.changes)
                    publish_setting_edit(change.key, change.before, change.after);
            publish(WorkspaceChangeReasons::Settings);
        }
        return result;
    }

    CommandResult remove_filament_preset(const PresetRemoval& removal) override
    {
        const auto result = m_settings.remove_filament(removal);
        if (result.succeeded())
            publish(WorkspaceChangeReasons::Settings);
        return result;
    }

    // The All settings panel's table is whatever a test put in `catalog`;
    // the fake's own settings are the process values the tools read.
    SettingsCatalog settings_catalog() const override { return catalog; }
    SettingsCatalog catalog;

    // The panel's edits take what they name out of `catalog`, as one named
    // undo step; `own_setting_edits` keeps each request, refused or not.
    CommandResult edit_own_setting(ObjectId id, const OwnSettingEdit& edit) override
    {
        own_setting_edits.emplace_back(id, edit);
        const auto object = std::find_if(catalog.objects.begin(), catalog.objects.end(),
                                         [&](const CatalogObject& item) { return item.id == id; });
        if (object == catalog.objects.end())
            return CommandResult::failure(WorkspaceError::NotFound, "Object does not exist in the current project session");
        const auto named = [&](const SetupLocalOverride& local) {
            return local.action == edit.action && local.kind == edit.kind &&
                   (edit.action == OwnSettingAction::Remove ||
                    (local.key == edit.key && local.value == edit.value && local.target == edit.target));
        };
        auto& overrides = object->overrides;
        const auto count = std::count_if(overrides.begin(), overrides.end(), named);
        if (edit.action == OwnSettingAction::None)
            return CommandResult::failure(WorkspaceError::Refused, "The All settings panel offers nothing like that");
        if (count == 0)
            return CommandResult::failure(WorkspaceError::NoChange, object->name + " no longer sets that itself");
        const auto first = std::find_if(overrides.begin(), overrides.end(), named);
        save_undo(edit.action == OwnSettingAction::Remove ? (count == 1 ? "Remove " + edit.kind :
                                                             "Remove " + std::to_string(count) + " " + edit.kind + "s")
                                                          : "Use project value for " + first->label);
        overrides.erase(std::remove_if(overrides.begin(), overrides.end(), named), overrides.end());
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }
    std::vector<std::pair<ObjectId, OwnSettingEdit>> own_setting_edits;

    // Fixture-only seams for pre-existing dependencies and an unannounced edit.
    void set_setting_for_testing(const std::string& key, std::string value, bool notify = true)
    {
        const std::string before = m_settings.values.at(key);
        m_settings.values.at(key) = std::move(value);
        if (notify) {
            publish_setting_edit(key, before, m_settings.values.at(key));
            publish(WorkspaceChangeReasons::Settings);
        }
    }
    void set_settings_available_for_testing(bool available) { m_settings_available = available; }
    // A preview that breaks its contract: it refuses without naming an issue.
    void set_preview_refuses_without_issue_for_testing(bool refuses) { m_preview_refuses_without_issue = refuses; }
    // The fixture's filament and printer presets, to arrange what a test needs.
    FakeSettings& settings_for_testing() { return m_settings; }
    // Switching presets moves the baseline the deltas are measured from, which
    // a fixture can only say outright.
    void set_process_preset_for_testing(std::string name)
    {
        m_process_preset = std::move(name);
        publish_edit({EditKind::Preset, EditActor::Person, m_process_preset});
        publish(WorkspaceChangeReasons::Settings);
    }

    // The edit the real adapter reports for a preset the person picks by hand
    // (the header's filament chip), named as OrcaSlicer names the preset
    // ("Generic ABS @System"); the selection itself is apply_printer_setup's.
    void report_preset_edit_for_testing(std::string location, std::string name)
    {
        WorkspaceEdit edit{EditKind::Preset, EditActor::Person, std::move(name)};
        edit.location = std::move(location);
        publish_edit(std::move(edit));
        publish(WorkspaceChangeReasons::Settings);
    }

    // A real undo step that changes nothing the fake projects, named as
    // OrcaSlicer names its steps (possibly empty), e.g. one paint stroke.
    void record_step_for_testing(std::string name)
    {
        save_undo(std::move(name));
        publish(WorkspaceChangeReasons::History);
    }
    // The real adapter reads this from the OS; a fixture states it outright so
    // a test can describe a machine with no regional currency at all.
    void set_currency_for_testing(std::string code) { m_currency = std::move(code); }

    CommandResult select_object(ObjectId id) override
    {
        if (CommandResult validation = validate(id); !validation.succeeded())
            return validation;
        if (m_snapshot.selection_status == SelectionStatus::Objects && m_snapshot.selected_objects == std::vector<ObjectId>{id})
            return CommandResult::failure(WorkspaceError::NoChange, "Object is already selected");

        m_snapshot.selection_status = SelectionStatus::Objects;
        m_snapshot.selected_objects = {id};
        publish(WorkspaceChangeReasons::Selection);
        return CommandResult::success();
    }

    CommandResult rename_object(ObjectId id, const std::string& name) override
    {
        if (name.empty() || std::all_of(name.begin(), name.end(), [](unsigned char ch) { return std::isspace(ch) != 0; }))
            return CommandResult::failure(WorkspaceError::InvalidArgument, "Object name cannot be empty");
        if (CommandResult validation = validate(id); !validation.succeeded())
            return validation;

        const WorkspaceObject* object = find_object(id);
        if (object != nullptr && object->name == name)
            return CommandResult::failure(WorkspaceError::NoChange, "Object already has that name");

        save_undo("Rename Object");
        for_each_object(id, [&name](WorkspaceObject& item) { item.name = name; });
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }

    CommandResult duplicate_object(ObjectId id) override
    {
        if (CommandResult validation = validate(id); !validation.succeeded())
            return validation;

        const WorkspaceObject* source = find_object(id);
        if (source == nullptr)
            return CommandResult::failure(WorkspaceError::NotFound, "Object is unavailable");

        save_undo("Duplicate");
        const ObjectId new_id(m_session, ++m_last_object_id);
        WorkspaceObject copy = *source;
        copy.id              = new_id;
        for (WorkspacePlate& plate : m_snapshot.plates) {
            const bool contains_source = std::any_of(plate.objects.begin(), plate.objects.end(),
                                                     [id](const WorkspaceObject& item) { return item.id == id; });
            if (contains_source)
                plate.objects.emplace_back(copy);
        }
        m_known_object_ids.insert(new_id);
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::History);
        return CommandResult::success(new_id);
    }

    CommandResult remove_object(ObjectId id) override
    {
        if (CommandResult validation = validate(id); !validation.succeeded())
            return validation;

        save_undo("Delete Object");
        for (WorkspacePlate& plate : m_snapshot.plates) {
            plate.objects.erase(std::remove_if(plate.objects.begin(), plate.objects.end(),
                                               [id](const WorkspaceObject& item) { return item.id == id; }),
                                plate.objects.end());
        }
        m_snapshot.selected_objects.erase(std::remove(m_snapshot.selected_objects.begin(), m_snapshot.selected_objects.end(), id),
                                          m_snapshot.selected_objects.end());
        WorkspaceChangeReasons reasons = WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::History;
        if (m_snapshot.selected_objects.empty() && m_snapshot.selection_status == SelectionStatus::Objects) {
            m_snapshot.selection_status = SelectionStatus::None;
            reasons |= WorkspaceChangeReasons::Selection;
        }
        publish(reasons);
        return CommandResult::success();
    }

    CommandResult undo() override
    {
        if (m_undo.empty())
            return CommandResult::failure(WorkspaceError::Refused, "Nothing to undo");

        const WorkspaceSnapshot before = m_snapshot;
        m_redo.emplace_back(m_snapshot);
        m_snapshot = std::move(m_undo.back());
        m_undo.pop_back();
        m_redo_names.push_back(std::move(m_undo_names.back()));
        m_undo_names.pop_back();
        remember_ids();
        publish_edit({EditKind::Undo, EditActor::Person, m_redo_names.back()});
        publish(changes_between(before, m_snapshot) | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }

    CommandResult redo() override
    {
        if (m_redo.empty())
            return CommandResult::failure(WorkspaceError::Refused, "Nothing to redo");

        const WorkspaceSnapshot before = m_snapshot;
        m_undo.emplace_back(m_snapshot);
        m_snapshot = std::move(m_redo.back());
        m_redo.pop_back();
        m_undo_names.push_back(std::move(m_redo_names.back()));
        m_redo_names.pop_back();
        remember_ids();
        publish_edit({EditKind::Redo, EditActor::Person, m_undo_names.back()});
        publish(changes_between(before, m_snapshot) | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }

    std::string auxiliary_data_dir() const override
    {
        if (m_auxiliary_dir.empty())
            m_auxiliary_dir = fresh_auxiliary_dir();
        std::filesystem::create_directories(m_auxiliary_dir);
        return m_auxiliary_dir;
    }

    CommandResult export_project_archive(const std::string& file_path) override
    {
        nlohmann::json archive{{"fakeWorkspaceArchive", 1}, {"snapshot", snapshot_to_json(m_snapshot)}};
        std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
        if (!out.is_open())
            return CommandResult::failure(WorkspaceError::Failed, "The archive path is not writable");
        out << archive.dump(2);
        return out.good() ? CommandResult::success() :
                            CommandResult::failure(WorkspaceError::Failed, "Writing the archive failed");
    }

    CommandResult import_objects(const ImportRequest& request, LoadReport& report,
                                 std::vector<ObjectId>& added) override
    {
        const std::string& file_path = request.path;
        std::ifstream in(std::filesystem::u8path(file_path), std::ios::binary);
        if (!in.is_open())
            return CommandResult::failure(WorkspaceError::InvalidArgument, "The model file does not exist");

        // Add one object named after the file to the active plate (or the first
        // plate). This is an additive manufacturing change, not a replacement.
        std::string name = std::filesystem::path(file_path).stem().string();
        if (name.empty())
            name = "Imported model";

        save_undo("Import model");
        const ObjectId new_id(m_session, ++m_last_object_id);
        WorkspaceObject object;
        object.id   = new_id;
        object.name = name;
        object.instances.push_back({});
        WorkspacePlate* target = nullptr;
        for (WorkspacePlate& plate : m_snapshot.plates)
            if (plate.active) {
                target = &plate;
                break;
            }
        if (target == nullptr && !m_snapshot.plates.empty())
            target = &m_snapshot.plates.front();
        if (target == nullptr) {
            WorkspacePlate plate;
            plate.id     = PlateId(m_session, ++m_last_object_id);
            plate.name   = "Plate 1";
            plate.active = true;
            m_snapshot.plates.push_back(plate);
            m_snapshot.active_plate = plate.id;
            target                  = &m_snapshot.plates.back();
        }
        target->objects.push_back(object);
        m_known_object_ids.insert(new_id);
        last_import = request;
        report      = scripted_report(request.path, /*opened=*/false);
        added.push_back(new_id);
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::History);
        return CommandResult::success(new_id);
    }
    ImportRequest last_import;

    // Objects and copies go; parts and plates are recorded only, since the
    // fixture keeps neither.
    // Seeing and exporting. A render is a fixed tiny PNG; attachments are
    // what a test puts in; a slice has three layers and three lines of
    // G-code; an export writes the kind's name into the file.
    CommandResult render_view(const RenderRequest& request, RenderedImage& image) override
    {
        const auto plate = request.plate ? request.plate : m_snapshot.active_plate;
        if (!plate || std::none_of(m_snapshot.plates.begin(), m_snapshot.plates.end(), [&](const auto& p) { return p.id == *plate; }))
            return CommandResult::failure(WorkspaceError::NotFound, "That plate is not in the open project. Read workspace_inspect for the plate ids.");
        image = {*plate, request.view, request.width, request.height, std::string("\x89PNG\r\n\x1a\n", 8)};
        return CommandResult::success();
    }

    CommandResult read_attachment(const std::string& id, AttachmentContent& content) const override
    {
        const auto found = m_attachment_contents.find(id);
        if (found == m_attachment_contents.end())
            return CommandResult::failure(WorkspaceError::NotFound, "The project has no attachment " + id);
        content = found->second;
        return CommandResult::success();
    }
    std::map<std::string, AttachmentContent> m_attachment_contents;

    mutable SliceInspectRequest m_last_inspect;
    SliceInspection inspect_slice(const SliceInspectRequest& request) const override
    {
        SliceInspection inspection;
        m_last_inspect = request;
        if (!request.file.empty()) {
            // What a file holds is OrcaSlicer's reader's answer, tested with it.
            inspection.valid = request.view != SliceInspectRequest::View::Layers;
            if (request.view == SliceInspectRequest::View::Settings) {
                inspection.settings      = {{"wall_loops", "2", "4"}};
                inspection.long_settings = {"machine_start_gcode"};
                inspection.main_settings = {{"layer_height", "0.2"}};
            } else if (request.view == SliceInspectRequest::View::Gcode)
                inspection.gcode = "G28\n";
            else
                inspection.reason = "This file does not mark its layers in a way the app knows.";
            return inspection;
        }
        const auto plate = std::find_if(m_snapshot.plates.begin(), m_snapshot.plates.end(), [&](const auto& p) { return p.id == request.plate; });
        if (plate == m_snapshot.plates.end() || !plate->sliced)
            return inspection;
        inspection.valid = true;
        if (request.view == SliceInspectRequest::View::Gcode) {
            inspection.gcode      = "G28\nG1 X10\nM104 S0\n";
            inspection.first_line = request.first;
            return inspection;
        }
        inspection.layer_count = 3;
        for (std::size_t index = request.first; index < 3 && index < request.first + request.count; ++index)
            inspection.layers.push_back({index, 0.2 * double(index + 1), 0.2, 30, {"Outer wall"}, 20, 60, 0, 100, 215, 215, 1, 8});
        if (request.first + request.count < 3)
            inspection.next = request.first + request.count;
        return inspection;
    }

    CommandResult check_export(const ExportRequest& request) const override
    {
        // With no path, the person picks the place next, in the Save window.
        if (!request.path.empty() && !std::filesystem::u8path(request.path).is_absolute())
            return CommandResult::failure(WorkspaceError::InvalidArgument, "The export path must be absolute");
        std::error_code error;
        if (request.kind != "presets" && !request.path.empty() && std::filesystem::exists(std::filesystem::u8path(request.path), error) &&
            !request.overwrite)
            return CommandResult::failure(WorkspaceError::InvalidArgument, request.path + " exists; pass overwrite to replace it");
        if (request.plate && std::none_of(m_snapshot.plates.begin(), m_snapshot.plates.end(), [&](const auto& p) { return p.id == *request.plate; }))
            return CommandResult::failure(WorkspaceError::NotFound, "That plate is not in the open project. Read workspace_inspect for the plate ids.");
        if (request.kind == "gcode" &&
            std::none_of(m_snapshot.plates.begin(), m_snapshot.plates.end(), [](const auto& p) { return p.sliced; }))
            return CommandResult::failure(WorkspaceError::NeedsStep, "Slice the plate first; it has no current G-code");
        return CommandResult::success();
    }

    CommandResult export_file(const ExportRequest& request, ExportResult& result) override
    {
        if (CommandResult checked = check_export(request); !checked.succeeded())
            return checked;
        std::ofstream(std::filesystem::u8path(request.path), std::ios::binary) << request.kind;
        result = {{request.path}, request.kind.size()};
        ++exports;
        return CommandResult::success();
    }
    std::size_t exports{0};

    CommandResult cancel_slice(bool& stopped) override
    {
        stopped = m_snapshot.slicing.running;
        if (stopped)
            finish_slice_for_testing(false);
        return CommandResult::success();
    }

    CommandResult cancel_job(const std::string& handle, bool& stopped) override
    {
        for (WorkspaceJob& job : m_snapshot.jobs)
            if (job.handle == handle) {
                stopped = job.state == "running";
                if (stopped)
                    job.state = "cancelled";
                return CommandResult::success();
            }
        return CommandResult::failure(WorkspaceError::NotFound, "No job has the handle " + handle);
    }

    // Reshaping: a divide or a split makes two pieces, the second a new
    // object; a merge makes a new object of the listed ones; a repair closes
    // the fixture's open edges once.
    CommandResult preview_divide(ObjectId id, const DivideRequest& request, DivideResult& result) const override
    {
        if (CommandResult validation = validate(id); !validation.succeeded())
            return validation;
        if (request.mode == DivideRequest::Mode::Plane && !request.keep_upper && !request.keep_lower)
            return CommandResult::failure(WorkspaceError::InvalidArgument, "A cut keeps a piece");
        result = {};
        result.overhang_area_before = 100;
        result.pieces = {{std::nullopt, "lower", 4000, {20, 20, 10}, {0, 0, 5}, 0},
                         {std::nullopt, "upper", 4000, {20, 20, 10}, {0, 0, 5}, 25}};
        return CommandResult::success();
    }

    CommandResult divide_object(ObjectId id, const DivideRequest& request, DivideResult& result) override
    {
        if (CommandResult checked = preview_divide(id, request, result); !checked.succeeded())
            return checked;
        save_undo("Cut by Plane");
        const ObjectId added(m_session, ++m_last_object_id);
        for (WorkspacePlate& plate : m_snapshot.plates)
            for (std::size_t index = 0; index < plate.objects.size(); ++index)
                if (plate.objects[index].id == id) {
                    WorkspaceObject copy = plate.objects[index];
                    copy.id   = added;
                    copy.name = copy.name + " (upper)";
                    plate.objects.push_back(copy);
                    break;
                }
        m_known_object_ids.insert(added);
        result.pieces[0].object = id;
        result.pieces[1].object = added;
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }

    CommandResult merge_objects(const std::vector<ObjectId>& ids, ObjectId& merged) override
    {
        if (ids.size() < 2)
            return CommandResult::failure(WorkspaceError::InvalidArgument, "Merge 2 to 16 objects");
        for (ObjectId id : ids)
            if (CommandResult validation = validate(id); !validation.succeeded())
                return validation;
        save_undo("Assemble");
        WorkspaceObject assembly = *find_object(ids.front());
        assembly.id   = ObjectId(m_session, ++m_last_object_id);
        assembly.name = "Assembly";
        for (WorkspacePlate& plate : m_snapshot.plates)
            plate.objects.erase(std::remove_if(plate.objects.begin(), plate.objects.end(),
                                               [&ids](const WorkspaceObject& o) { return std::find(ids.begin(), ids.end(), o.id) != ids.end(); }),
                                plate.objects.end());
        m_snapshot.plates.front().objects.push_back(assembly);
        m_known_object_ids.insert(assembly.id);
        merged = assembly.id;
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }

    CommandResult repair_object(ObjectId id, RepairResult& result) override
    {
        if (CommandResult validation = validate(id); !validation.succeeded())
            return validation;
        result = {m_open_edges > 0, m_open_edges, 0, 12, m_open_edges > 0 ? 14u : 12u, 1, 1, 8000, 8000};
        if (m_open_edges > 0) {
            save_undo("Repairing model object");
            m_open_edges = 0;
            publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::History);
        }
        return CommandResult::success();
    }
    std::size_t m_open_edges{2};
    mutable SliceReportRequest last_slice_request;

    // Shapes: every fixture object's solid parts span (-10, -10, 0) to
    // (10, 10, 20). New parts get ids from 1001 up, and a solid part changes
    // the object's parts, so the object's regions no longer find it, as in
    // the app.
    CommandResult add_shapes(ObjectId id, const std::vector<ShapeRequest>& shapes, std::vector<AddedPart>& added) override
    {
        added.clear();
        if (shapes.empty() || shapes.size() > kShapeLimit)
            return CommandResult::failure(WorkspaceError::InvalidArgument, "Add 1 to 16 shapes at a time");
        if (CommandResult validation = validate(id); !validation.succeeded())
            return validation;
        for (const ShapeRequest& shape : shapes) {
            std::string problem = shape_problem(shape);
            if (problem.empty() && shape.type == "negative_part")
                problem = negative_part_outside(shape.shape, {Vec3{-10, -10, 0}, Vec3{10, 10, 20}}, object_name(id));
            if (!problem.empty())
                return CommandResult::failure(WorkspaceError::InvalidArgument, std::move(problem));
        }
        save_undo("Add primitive");
        for (const ShapeRequest& shape : shapes) {
            added.push_back({++m_last_part_id, shape.type, region_geometry_words(shape.shape)});
            if (shape.type == "part")
                m_reshaped_objects.insert(id.value());
        }
        added_shapes.insert(added_shapes.end(), shapes.begin(), shapes.end());
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }
    std::vector<ShapeRequest>  added_shapes;
    std::uint64_t              m_last_part_id{1000};
    std::set<std::uint64_t>    m_reshaped_objects;

    // Regions: resolved against the fixture's objects, with artifacts that are
    // present until a test says otherwise. Faces paint facets 0 to 2.
    CommandResult plan_regions(const std::vector<RegionRequest>& requests, const std::vector<RegionRecord>& stored,
                               std::vector<RegionRecord>& planned) const override
    {
        planned.clear();
        if (requests.empty() || requests.size() > kRegionLimit)
            return CommandResult::failure(WorkspaceError::InvalidArgument, "Annotate 1 to 32 regions at a time");
        for (const RegionRequest& request : requests) {
            const RegionRecord* existing = nullptr;
            for (const RegionRecord& record : stored)
                if (!request.region_id.empty() && record.id == request.region_id)
                    existing = &record;
            if (!request.region_id.empty() && existing == nullptr)
                return CommandResult::failure(WorkspaceError::NotFound, "There is no region " + request.region_id);
            RegionRecord record;
            record.kind = request.kind.empty() && existing ? existing->kind : request.kind;
            if (!region_kind(record.kind))
                return CommandResult::failure(WorkspaceError::InvalidArgument, "\"" + record.kind + "\" is not a region kind");
            const std::string geometry_type = request.geometry ? request.geometry->type : existing ? existing->geometry.type : std::string();
            if (!geometry_type.empty() && !region_kind_accepts(record.kind, geometry_type))
                return CommandResult::failure(WorkspaceError::InvalidArgument, "A " + record.kind + " region cannot be a " + geometry_type);
            const ObjectId object = request.object ? *request.object : ObjectId(m_snapshot.session, existing->object);
            if (CommandResult validation = validate(object); !validation.succeeded())
                return validation;
            if (request.geometry && !request.geometry->handle.empty() && m_changes.revision() != m_analysis_revision)
                return CommandResult::failure(WorkspaceError::FeatureExpired, "The project changed since the features were read");
            record.id          = existing ? existing->id : next_region_id(stored, planned);
            record.session     = m_snapshot.session.value();
            record.object      = object.value();
            record.object_name = object_name(object);
            record.part_facets = {12};
            record.geometry    = request.geometry ? *request.geometry : existing->geometry;
            record.geometry.handle.clear();
            if (record.geometry.type == "face")
                record.geometry.area = 400;
            if (record.geometry.type == "hole") {
                record.geometry.diameter = 5;
                record.geometry.length   = 20;
            }
            if (!region_kind_accepts(record.kind, record.geometry.type))
                return CommandResult::failure(WorkspaceError::InvalidArgument,
                                              "A " + record.kind + " region cannot be a " + record.geometry.type);
            record.extruder = request.extruder;
            record.settings = !request.settings.empty() ? request.settings : region_default_settings(record.kind);
            record.artifacts = region_artifact_plan(record);
            for (RegionArtifact& artifact : record.artifacts)
                if (artifact.type == "paint")
                    artifact.facets = {0, 1, 2};
            record.label = region_label(record);
            planned.push_back(std::move(record));
        }
        return CommandResult::success();
    }

    CommandResult apply_regions(const std::vector<RegionRecord>& planned, const std::vector<RegionRecord>& replaced,
                                std::vector<RegionRecord>& applied) override
    {
        save_undo("Annotate regions");
        for (const RegionRecord& record : replaced)
            m_region_artifacts.erase(record.id);
        for (const RegionRecord& record : planned)
            m_region_artifacts.insert(record.id);
        applied = planned;
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }

    CommandResult remove_regions(const std::vector<RegionRecord>& records) override
    {
        save_undo("Remove regions");
        for (const RegionRecord& record : records)
            m_region_artifacts.erase(record.id);
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }

    std::vector<RegionStatus> region_status(const std::vector<RegionRecord>& records) const override
    {
        std::vector<RegionStatus> statuses;
        for (const RegionRecord& record : records) {
            const ObjectId object(ProjectSessionId(record.session), record.object);
            RegionStatus   status{record, std::nullopt, true, true};
            if (record.session == m_snapshot.session.value() && validate(object).succeeded() &&
                !m_reshaped_objects.count(record.object)) {
                status.object            = object;
                status.binding_lost      = m_unbound_regions.count(record.id) > 0;
                status.artifacts_missing = m_region_artifacts.count(record.id) == 0;
            }
            statuses.push_back(std::move(status));
        }
        return statuses;
    }

    // Fixture seams: an Undo that took a region's artifacts, and a mesh edit
    // that took its geometry.
    void drop_region_artifacts_for_testing(const std::string& id) { m_region_artifacts.erase(id); }
    void unbind_region_for_testing(const std::string& id) { m_unbound_regions.insert(id); }

    CommandResult delete_items(const std::vector<DeleteItem>& items) override
    {
        for (const DeleteItem& item : items)
            if (item.kind != DeleteItem::Kind::Plate)
                if (CommandResult validation = validate(item.object); !validation.succeeded())
                    return validation;
        save_undo("Delete items");
        for (const DeleteItem& item : items) {
            if (item.kind == DeleteItem::Kind::Object)
                for (WorkspacePlate& plate : m_snapshot.plates)
                    plate.objects.erase(std::remove_if(plate.objects.begin(), plate.objects.end(),
                                                       [&](const WorkspaceObject& o) { return o.id == item.object; }),
                                        plate.objects.end());
            if (item.kind == DeleteItem::Kind::Instance)
                for_each_object(item.object, [&](WorkspaceObject& object) {
                    if (item.instance < object.instances.size())
                        object.instances.erase(object.instances.begin() + item.instance);
                });
        }
        last_delete = items;
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::Plates | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }
    std::vector<DeleteItem> last_delete;

    WorkspaceSubscription subscribe(WorkspaceChangedCallback callback) override
    {
        return m_changes.subscribe(std::move(callback));
    }

    // Test/support seam for an authoritative project replacement. All IDs from
    // the previous session become stale, history starts empty, and — like the
    // real adapter — the auxiliary data dir changes with the project.
    void replace_project(WorkspaceSnapshot replacement)
    {
        m_session = next_session();
        m_undo.clear();
        m_redo.clear();
        m_undo_names.clear();
        m_redo_names.clear();
        m_known_object_ids.clear();
        m_last_object_id = 0;
        m_outline        = {};
        m_auxiliary_dir  = fresh_auxiliary_dir();
        install_snapshot(std::move(replacement));
        remember_ids();
        publish(WorkspaceChangeReasons::Project | WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::Plates |
                WorkspaceChangeReasons::Selection | WorkspaceChangeReasons::History);
    }

    // Test seam for the project/printer facts that Orca owns; the fake treats
    // a setup change like any other committed workspace change.
    void set_setup(WorkspaceSetup setup)
    {
        if (m_snapshot.setup == setup)
            return;
        m_snapshot.setup = std::move(setup);
        publish(WorkspaceChangeReasons::Project);
    }

    // Publishing here is part of the contract, not a fixture convenience: a
    // Starting a run is a Plates change: whether a slice is in flight is part
    // of what a plate can currently say about itself.
    CommandResult start_slice(std::optional<PlateId> plate, bool preempt) override
    {
        if (m_snapshot.slicing.running && !preempt)
            return CommandResult::failure(WorkspaceError::Busy,
                                          "A slice is already running. Wait for it, or ask again with preempt.");
        if (plate) {
            if (plate->session() != m_snapshot.session)
                return CommandResult::failure(WorkspaceError::StaleId, "That plate belongs to a project that is no longer open");
            const auto found = std::find_if(m_snapshot.plates.begin(), m_snapshot.plates.end(),
                                            [&plate](const WorkspacePlate& candidate) { return candidate.id == *plate; });
            if (found == m_snapshot.plates.end())
                return CommandResult::failure(WorkspaceError::NotFound, "That plate is not in the open project. Read workspace_inspect for the plate ids.");
        }
        ++slice_starts;
        // As OrcaSlicer decides inside the call that asks: its check refuses
        // the plate and records why, or every plate named is already sliced
        // and nothing runs, or a run begins.
        const auto named = [&plate](const WorkspacePlate& candidate) { return !plate || candidate.id == *plate; };
        WorkspacePlate* first = nullptr;
        bool all_sliced = !m_snapshot.plates.empty();
        for (WorkspacePlate& candidate : m_snapshot.plates)
            if (named(candidate)) {
                first = first ? first : &candidate;
                all_sliced = all_sliced && candidate.sliced;
            }
        if (refusal && first != nullptr) {
            record_failure_for_testing(*first, *refusal);
            return CommandResult::success();
        }
        if (all_sliced && !m_snapshot.slicing.running)
            return CommandResult::success();
        m_snapshot.slicing.running = true;
        m_snapshot.slicing.plate   = first ? std::optional<PlateId>(first->id) : std::optional<PlateId>();
        m_snapshot.slicing.percent = 0;
        if (first != nullptr)
            first->slice_failure.reset();
        publish(WorkspaceChangeReasons::Slicing);
        return CommandResult::success();
    }

    // While set, OrcaSlicer's check refuses every slice asked for, as it does
    // until the setting it names changes.
    std::optional<SliceFailure> refusal;

    // A failure recorded on a plate, numbered as the adapter numbers them:
    // the same reason again keeps its number.
    void record_failure_for_testing(WorkspacePlate& plate, SliceFailure failure)
    {
        if (plate.slice_failure && plate.slice_failure->same_reason(failure))
            return;
        failure.sequence    = ++m_failure_sequence;
        plate.slice_failure = std::move(failure);
        publish(WorkspaceChangeReasons::Slicing);
    }
    std::uint64_t m_failure_sequence{0};

    // The run in flight stops with an error.
    void fail_slice_for_testing(SliceFailure failure)
    {
        const auto plate   = m_snapshot.slicing.plate;
        m_snapshot.slicing = {};
        failure.kind       = SliceFailureKind::Failed;
        for (WorkspacePlate& candidate : m_snapshot.plates)
            if (plate && candidate.id == *plate) {
                candidate.sliced = false;
                if (!candidate.slice_failure || !candidate.slice_failure->same_reason(failure))
                    failure.sequence = ++m_failure_sequence, candidate.slice_failure = failure;
            }
        publish(WorkspaceChangeReasons::Slicing);
    }

    PresetListResult list_presets(const PresetQuery& query) const override
    {
        PresetListResult result;
        const auto found = m_presets.find(query.kind);
        if (found == m_presets.end())
            return result;
        std::size_t offset = query.cursor.empty() ? 0 : std::stoull(query.cursor), skipped = 0;
        for (const PresetEntry& preset : found->second) {
            if (query.compatible_only && !preset.compatible)
                continue;
            if (!query.text.empty() && preset.name.find(query.text) == std::string::npos &&
                preset.label.find(query.text) == std::string::npos)
                continue;
            ++result.total;
            if (skipped++ < offset)
                continue;
            if (result.items.size() >= query.limit) {
                result.truncated = true;
                continue;
            }
            result.items.push_back(preset);
        }
        if (result.truncated)
            result.next_cursor = std::to_string(offset + result.items.size());
        return result;
    }

    void set_presets_for_testing(PresetKind kind, std::vector<PresetEntry> presets)
    {
        m_presets[kind] = std::move(presets);
    }

    std::vector<PrinterDevice> printers() const override { return m_printers; }

    ConfiguredPrinter configured_printer() const override { return m_configured_printer; }

    // Placement moves the fixture's transform the way the request says and
    // records the request; auto-orient leaves a running job to finish.
    CommandResult place_object(ObjectId id, const PlacementRequest& request, const std::string& job_handle,
                               PlacementResult& result) override
    {
        if (CommandResult validation = validate(id); !validation.succeeded())
            return validation;
        if (!request.face_down.empty() && m_changes.revision() != m_analysis_revision)
            return CommandResult::failure(WorkspaceError::FeatureExpired, "The project changed since the features were read");
        last_placement = request;
        save_undo("Place object");
        ObjectTransform placed;
        for_each_object(id, [&](WorkspaceObject& object) {
            if (request.instance >= object.instances.size()) return;
            auto& transform = object.instances[request.instance];
            if (request.rotate)
                for (int axis = 0; axis < 3; ++axis) transform.rotation[axis] += (*request.rotate)[axis];
            if (request.position) {
                transform.position[0] = (*request.position)[0];
                transform.position[1] = (*request.position)[1];
            }
            if (request.scale)
                for (int axis = 0; axis < 3; ++axis) transform.scale[axis] *= (*request.scale)[axis];
            placed = transform;
        });
        if (request.auto_orient) {
            m_snapshot.jobs.push_back({job_handle, "orient", "running", {}});
            result.orienting = true;
        }
        result.object    = id;
        result.transform = placed;
        result.size      = {20, 20, 20};
        publish(WorkspaceChangeReasons::Transform | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }
    void finish_job_for_testing(const std::string& handle, std::string state, std::vector<ObjectId> not_placed = {})
    {
        for (WorkspaceJob& job : m_snapshot.jobs)
            if (job.handle == handle) {
                job.state      = std::move(state);
                job.not_placed = std::move(not_placed);
            }
        publish(WorkspaceChangeReasons::Plates | WorkspaceChangeReasons::Transform);
    }
    PlacementRequest last_placement;

    // Quantity is the fixture's instance count; a plate row without an id
    // adds a plate; arrange leaves a running job.
    CommandResult lay_out(const LayoutRequest& request, const std::string& job_handle, LayoutResult& result) override
    {
        for (const LayoutObject& row : request.objects)
            if (CommandResult validation = validate(row.id); !validation.succeeded())
                return validation;
        last_layout = request;
        save_undo("Lay out plates");
        for (const LayoutObject& row : request.objects)
            for_each_object(row.id, [&](WorkspaceObject& object) {
                if (row.quantity) object.instances.resize(*row.quantity);
                if (row.name) object.name = *row.name;
                if (row.enabled) m_disabled[object.id.value()] = !*row.enabled;
            });
        for (const LayoutPlate& row : request.plates) {
            WorkspacePlate* target = nullptr;
            if (!row.id) {
                WorkspacePlate plate;
                plate.id   = PlateId(m_session, 1000 + m_snapshot.plates.size());
                plate.name = row.name.value_or("Plate " + std::to_string(m_snapshot.plates.size() + 1));
                m_snapshot.plates.push_back(plate);
                result.added_plates.push_back(plate.id);
                target = &m_snapshot.plates.back();
            } else {
                for (WorkspacePlate& plate : m_snapshot.plates)
                    if (plate.id == *row.id) target = &plate;
            }
            if (target != nullptr && row.bed_type) target->bed_type = *row.bed_type;
        }
        if (request.arrange) {
            m_snapshot.jobs.push_back({job_handle, "arrange", "running", {}});
            result.arranging = true;
        }
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::Plates | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }
    LayoutRequest last_layout;
    // A layout's enabled, per object: the fake switches every copy at once.
    std::map<std::uint64_t, bool> m_disabled;

    // Analysis answers are scripted per object; a handle is good for the
    // revision the fixture was given and expires after it.
    CommandResult analyze_object(ObjectId id, const AnalysisRequest& request, ObjectAnalysis& result) const override
    {
        if (CommandResult validation = validate(id); !validation.succeeded())
            return validation;
        const auto found = m_analyses.find(id.value());
        if (found == m_analyses.end())
            return CommandResult::failure(WorkspaceError::Refused, "No analysis scripted for this object");
        if (request.mesh) result.mesh = found->second.mesh;
        if (request.features) result.features = found->second.features;
        if (request.fit) result.fit = found->second.fit;
        if (request.orientations) {
            last_candidates     = request.candidates;
            result.orientations = found->second.orientations;
        }
        if (request.measure) {
            if (m_changes.revision() != m_analysis_revision)
                return CommandResult::failure(WorkspaceError::FeatureExpired, "The project changed since the features were read");
            result.measurement = found->second.measurement;
        }
        return CommandResult::success();
    }
    void set_analysis_for_testing(ObjectId id, ObjectAnalysis analysis)
    {
        m_analyses[id.value()] = std::move(analysis);
        m_analysis_revision    = m_changes.revision();
    }
    std::map<std::uint64_t, ObjectAnalysis> m_analyses;
    std::uint64_t m_analysis_revision{0};
    mutable std::vector<OrientationCandidate> last_candidates;

    std::vector<ObjectDetails> object_details() const override
    {
        std::vector<ObjectDetails> result;
        for (const WorkspacePlate& plate : m_snapshot.plates)
            for (const WorkspaceObject& object : plate.objects) {
                ObjectDetails row;
                row.id        = object.id;
                row.name      = object.name;
                row.plates    = {plate.id};
                row.instances = object.instances.size();
                row.parts     = 1;
                const auto disabled     = m_disabled.find(object.id.value());
                row.printable           = disabled == m_disabled.end() || !disabled->second;
                row.printable_instances = row.printable ? row.instances : 0;
                result.push_back(row);
            }
        return result;
    }
    // The Plates pane's outline is a fixture of its own: a test states the
    // copies, volumes and flags it needs, and the fake moves only what the
    // pane's commands can move -- the active plate, the plate count, and the
    // selection. Plate membership of the snapshot's objects is not derived
    // from it, so a test that needs both states them both.
    ProjectOutline outline() const override
    {
        ProjectOutline result = m_outline;
        result.session        = m_session;
        return result;
    }
    // Ids in a fixture outline name raw values; the fake binds them to its own
    // session, as the real adapter mints every id in the open project.
    void set_outline_for_testing(ProjectOutline outline)
    {
        const auto bind = [this](auto id) { return decltype(id)(m_session, id.value()); };
        for (OutlinePlate& plate : outline.plates)
            plate.id = bind(plate.id);
        for (OutlineObject& object : outline.objects) {
            object.id = bind(object.id);
            for (OutlineCopy& copy : object.copies) {
                copy.id = bind(copy.id);
                if (copy.plate)
                    copy.plate = bind(*copy.plate);
            }
            for (OutlineVolume& volume : object.volumes)
                volume.id = bind(volume.id);
        }
        for (InstanceId& id : outline.selected_copies)
            id = bind(id);
        for (VolumeId& id : outline.selected_volumes)
            id = bind(id);
        m_outline = std::move(outline);
        publish(WorkspaceChangeReasons::Contents | WorkspaceChangeReasons::Plates | WorkspaceChangeReasons::Selection);
    }
    CommandResult select_plate(PlateId id) override
    {
        if (!id)
            return CommandResult::failure(WorkspaceError::InvalidId, "Plate ID is invalid");
        if (id.session() != m_session)
            return CommandResult::failure(WorkspaceError::StaleId, "Plate ID belongs to an earlier project session");
        const auto found = std::find_if(m_outline.plates.begin(), m_outline.plates.end(),
                                        [id](const OutlinePlate& plate) { return plate.id == id; });
        if (found == m_outline.plates.end())
            return CommandResult::failure(WorkspaceError::NotFound, "Plate does not exist in the current project session");
        if (found->active)
            return CommandResult::failure(WorkspaceError::NoChange, "Plate is already active");
        for (OutlinePlate& plate : m_outline.plates)
            plate.active = plate.id == id;
        for (WorkspacePlate& plate : m_snapshot.plates)
            plate.active = plate.id == id;
        m_snapshot.active_plate = id;
        publish(WorkspaceChangeReasons::Plates);
        return CommandResult::success();
    }
    // A fixture states which actions a plate offers and the fake records what
    // was run on it; the real preconditions live in the adapter.
    void set_plate_actions_for_testing(std::vector<PlateAction> actions) { m_plate_actions = std::move(actions); }
    std::vector<std::pair<PlateId, PlateAction>> plate_actions_run;
    std::vector<PlateAction> plate_actions(PlateId id) const override
    {
        const auto found = std::find_if(m_outline.plates.begin(), m_outline.plates.end(),
                                        [id](const OutlinePlate& plate) { return plate.id == id; });
        return found == m_outline.plates.end() ? std::vector<PlateAction>{} : m_plate_actions;
    }
    CommandResult run_plate_action(PlateId id, PlateAction action) override
    {
        if (!id)
            return CommandResult::failure(WorkspaceError::InvalidId, "Plate ID is invalid");
        if (id.session() != m_session)
            return CommandResult::failure(WorkspaceError::StaleId, "Plate ID belongs to an earlier project session");
        const std::vector<PlateAction> offered = plate_actions(id);
        if (offered.empty() && std::none_of(m_outline.plates.begin(), m_outline.plates.end(),
                                            [id](const OutlinePlate& plate) { return plate.id == id; }))
            return CommandResult::failure(WorkspaceError::NotFound, "Plate does not exist in the current project session");
        if (std::find(offered.begin(), offered.end(), action) == offered.end())
            return CommandResult::failure(WorkspaceError::Refused, "That action does not apply to this plate");
        plate_actions_run.emplace_back(id, action);
        return CommandResult::success();
    }
    // Object actions work the same way: a fixture states what an object offers,
    // and the fake records what ran.
    void set_object_actions_for_testing(std::vector<ObjectAction> actions) { m_object_actions = std::move(actions); }
    struct ObjectActionRun { ObjectId object; ObjectAction action; int slot; };
    std::vector<ObjectActionRun> object_actions_run;
    std::vector<InstanceId>      copies_toggled;
    std::vector<ObjectAction> object_actions(ObjectId id) const override
    {
        for (const OutlineObject& object : m_outline.objects)
            if (object.id == id)
                return m_object_actions;
        return {};
    }
    CommandResult run_object_action(ObjectId id, ObjectAction action, int slot = 0) override
    {
        if (!id)
            return CommandResult::failure(WorkspaceError::InvalidId, "Object ID is invalid");
        if (id.session() != m_session)
            return CommandResult::failure(WorkspaceError::StaleId, "Object ID belongs to an earlier project session");
        const std::vector<ObjectAction> offered = object_actions(id);
        if (std::find(offered.begin(), offered.end(), action) == offered.end())
            return CommandResult::failure(WorkspaceError::Refused, "That action does not apply to this object");
        object_actions_run.push_back({id, action, slot});
        return CommandResult::success();
    }
    std::vector<std::pair<ObjectId, CustomizationTool>> customizations_opened;
    CommandResult open_customization(ObjectId id, CustomizationTool tool) override
    {
        for (const OutlineObject& object : m_outline.objects)
            if (object.id == id) {
                customizations_opened.emplace_back(id, tool);
                return CommandResult::success();
            }
        return CommandResult::failure(WorkspaceError::NotFound, "Object does not exist in the current project session");
    }
    CommandResult toggle_copy_printable(InstanceId id) override
    {
        for (OutlineObject& object : m_outline.objects)
            for (OutlineCopy& copy : object.copies)
                if (copy.id == id) {
                    copy.printable = !copy.printable;
                    copies_toggled.push_back(id);
                    publish(WorkspaceChangeReasons::Contents);
                    return CommandResult::success();
                }
        return CommandResult::failure(WorkspaceError::NotFound, "Copy does not exist in the current project session");
    }
    CommandResult add_plate() override
    {
        save_undo("Add plate");
        OutlinePlate plate;
        // A fixture names its own ids, so mint one past every plate it has.
        std::uint64_t highest = m_last_object_id;
        for (const OutlinePlate& existing : m_outline.plates)
            highest = std::max(highest, existing.id.value());
        m_last_object_id = highest + 1;
        plate.id   = PlateId(m_session, m_last_object_id);
        plate.name = "Plate " + std::to_string(m_outline.plates.size() + 1);
        m_outline.plates.push_back(plate);
        for (OutlinePlate& item : m_outline.plates)
            item.active = item.id == plate.id;
        WorkspacePlate projected;
        projected.id   = plate.id;
        projected.name = plate.name;
        for (WorkspacePlate& item : m_snapshot.plates)
            item.active = false;
        projected.active = true;
        m_snapshot.plates.push_back(projected);
        m_snapshot.active_plate = plate.id;
        publish(WorkspaceChangeReasons::Plates | WorkspaceChangeReasons::History);
        return CommandResult::success();
    }
    CommandResult select_copy(InstanceId id) override
    {
        if (!id)
            return CommandResult::failure(WorkspaceError::InvalidId, "Copy ID is invalid");
        if (id.session() != m_session)
            return CommandResult::failure(WorkspaceError::StaleId, "Copy ID belongs to an earlier project session");
        for (const OutlineObject& object : m_outline.objects)
            for (const OutlineCopy& copy : object.copies)
                if (copy.id == id) {
                    if (m_outline.selected_copies == std::vector<InstanceId>{id})
                        return CommandResult::failure(WorkspaceError::NoChange, "Copy is already selected");
                    m_outline.selected_copies = {id};
                    m_outline.selected_volumes.clear();
                    m_snapshot.selection_status = SelectionStatus::Unsupported;
                    m_snapshot.selected_objects.clear();
                    publish(WorkspaceChangeReasons::Selection);
                    return CommandResult::success();
                }
        return CommandResult::failure(WorkspaceError::NotFound, "Copy does not exist in the current project session");
    }
    CommandResult select_volume(VolumeId id) override
    {
        if (!id)
            return CommandResult::failure(WorkspaceError::InvalidId, "Volume ID is invalid");
        if (id.session() != m_session)
            return CommandResult::failure(WorkspaceError::StaleId, "Volume ID belongs to an earlier project session");
        for (const OutlineObject& object : m_outline.objects)
            for (const OutlineVolume& volume : object.volumes)
                if (volume.id == id) {
                    if (object.volumes.size() < 2)
                        return CommandResult::failure(WorkspaceError::Refused,
                                                      "The app does not select a volume of a single-part object");
                    if (m_outline.selected_volumes == std::vector<VolumeId>{id})
                        return CommandResult::failure(WorkspaceError::NoChange, "Volume is already selected");
                    m_outline.selected_volumes = {id};
                    m_outline.selected_copies.clear();
                    m_snapshot.selection_status = SelectionStatus::Unsupported;
                    m_snapshot.selected_objects.clear();
                    publish(WorkspaceChangeReasons::Selection);
                    return CommandResult::success();
                }
        return CommandResult::failure(WorkspaceError::NotFound, "Volume does not exist in the current project session");
    }
    CommandResult rename_volume(VolumeId id, const std::string& name) override
    {
        if (std::all_of(name.begin(), name.end(), [](unsigned char ch) { return std::isspace(ch) != 0; }))
            return CommandResult::failure(WorkspaceError::InvalidArgument, "Part name cannot be empty");
        if (CommandResult selected = select_volume(id); !selected.succeeded() && selected.error != WorkspaceError::NoChange)
            return selected;
        OutlineVolume* volume = find_volume(id);
        if (volume->name == name)
            return CommandResult::failure(WorkspaceError::NoChange, "Part already has that name");
        volume->name = name;
        publish(WorkspaceChangeReasons::Contents);
        return CommandResult::success();
    }
    CommandResult set_volume_filament(VolumeId id, int slot) override
    {
        if (slot < 1 || slot > static_cast<int>(m_outline.filament_count))
            return CommandResult::failure(WorkspaceError::InvalidArgument, "That filament slot does not exist");
        if (!id)
            return CommandResult::failure(WorkspaceError::InvalidId, "Volume ID is invalid");
        if (id.session() != m_session)
            return CommandResult::failure(WorkspaceError::StaleId, "Volume ID belongs to an earlier project session");
        OutlineVolume* volume = find_volume(id);
        if (volume == nullptr)
            return CommandResult::failure(WorkspaceError::NotFound, "Volume does not exist in the current project session");
        if (volume->role != VolumeRole::Part && volume->role != VolumeRole::Modifier)
            return CommandResult::failure(WorkspaceError::Refused, "That part prints with no filament of its own");
        if (CommandResult selected = select_volume(id); !selected.succeeded() && selected.error != WorkspaceError::NoChange)
            return selected;
        if (volume->extruder == slot)
            return CommandResult::failure(WorkspaceError::NoChange, "Part already prints with that filament");
        volume->extruder = slot;
        publish(WorkspaceChangeReasons::Contents);
        return CommandResult::success();
    }
    OutlineVolume* find_volume(VolumeId id)
    {
        for (OutlineObject& object : m_outline.objects)
            for (OutlineVolume& volume : object.volumes)
                if (volume.id == id)
                    return &volume;
        return nullptr;
    }
    std::string current_process_preset() const override { return m_process_preset; }

    // A preset is known when set_presets_for_testing listed it, and
    // compatible when its entry says so. A printer switch replaces an
    // incompatible process, as Orca does.
    PrinterSetupPreview preview_printer_setup(const PrinterSetupRequest& request) const override
    {
        PrinterSetupPreview result;
        const auto find = [this](PresetKind kind, const std::string& name) -> const PresetEntry* {
            const auto found = m_presets.find(kind);
            if (found == m_presets.end()) return nullptr;
            for (const PresetEntry& entry : found->second)
                if (entry.name == name) return &entry;
            return nullptr;
        };
        result.resulting      = m_configured_printer;
        result.process_preset = m_process_preset;
        const bool printer_changes = request.printer_preset && *request.printer_preset != m_configured_printer.preset;
        if (request.printer_preset) {
            if (find(PresetKind::Printer, *request.printer_preset) == nullptr)
                result.issues.push_back({"unknown_preset", "No printer preset " + *request.printer_preset});
            result.resulting.preset = *request.printer_preset;
            if (const auto nozzles = m_printer_nozzles.find(*request.printer_preset); nozzles != m_printer_nozzles.end())
                result.resulting.nozzle_diameters = nozzles->second;
        }
        if (request.process_preset) {
            const PresetEntry* entry = find(PresetKind::Process, *request.process_preset);
            if (entry == nullptr) result.issues.push_back({"unknown_preset", "No process preset " + *request.process_preset});
            else if (!entry->compatible) result.issues.push_back({"incompatible_preset", "Not made for this printer"});
            else result.process_preset = entry->name;
        } else if (printer_changes && m_process_incompatible_after_printer) {
            result.substitutions.push_back({"process", m_process_preset, "not made for the new printer"});
        }
        // Filaments or colours past the last slot add slots, each a copy of
        // the last one with no colour of its own yet, as the real one does.
        const std::size_t wanted = std::max(request.filament_presets ? request.filament_presets->size() : 0,
                                            request.filament_colours ? request.filament_colours->size() : 0);
        if (wanted > result.resulting.filaments.size() && !result.resulting.filaments.empty()) {
            result.added_slots = wanted - result.resulting.filaments.size();
            ConfiguredFilament copy = result.resulting.filaments.back();
            copy.colour.clear();
            result.resulting.filaments.resize(wanted, copy);
        }
        if (request.filament_colours)
            for (std::size_t slot = 0; slot < request.filament_colours->size() && slot < result.resulting.filaments.size(); ++slot)
                if (!(*request.filament_colours)[slot].empty())
                    result.resulting.filaments[slot].colour = (*request.filament_colours)[slot];
        if (request.filament_presets)
            for (std::size_t slot = 0; slot < request.filament_presets->size(); ++slot) {
                const std::string& name = (*request.filament_presets)[slot];
                const PresetEntry* entry = find(PresetKind::Filament, name);
                if (entry == nullptr) {
                    result.issues.push_back({"unknown_preset", "No filament preset " + name});
                    continue;
                }
                // One not in the person's filament list yet is added there.
                if (!entry->set_up &&
                    std::find(result.added_filaments.begin(), result.added_filaments.end(), name) == result.added_filaments.end())
                    result.added_filaments.push_back(name);
                if (slot >= result.resulting.filaments.size()) {
                    result.issues.push_back({"invalid_arguments", "Too many filament slots"});
                    break;
                }
                result.resulting.filaments[slot].preset   = name;
                result.resulting.filaments[slot].material = m_filament_materials.count(name) ? m_filament_materials.at(name) : "";
            }
        if (request.plate_type) {
            if (std::find(m_plates.begin(), m_plates.end(), *request.plate_type) == m_plates.end())
                result.issues.push_back({"unsupported_plate", "Not a plate this printer offers"});
            else
                result.resulting.plate_type = *request.plate_type;
        }
        const bool process_changes = result.process_preset != m_process_preset || !result.substitutions.empty();
        if (m_process_dirty && (printer_changes || process_changes))
            result.unsaved_edits.push_back({"process", m_process_preset, 2});
        result.valid = result.issues.empty();
        return result;
    }

    CommandResult apply_printer_setup(const PrinterSetupRequest& request, PrinterSetupPreview& applied) override
    {
        applied = preview_printer_setup(request);
        if (!applied.valid)
            return CommandResult::failure(WorkspaceError::InvalidSettings, "The printer setup is invalid.");
        ++setup_applies;
        m_process_dirty = false;
        for (PresetEntry& entry : m_presets[PresetKind::Filament])
            if (std::find(applied.added_filaments.begin(), applied.added_filaments.end(), entry.name) != applied.added_filaments.end())
                entry.set_up = true;
        m_configured_printer = applied.resulting;
        m_process_preset     = applied.substitutions.empty() ? applied.process_preset : "substitute process";
        m_snapshot.setup.printer_preset = m_configured_printer.preset;
        // As the real snapshot does: the first slot's preset, and the plate
        // type on the active plate.
        if (request.filament_presets && !m_configured_printer.filaments.empty())
            m_snapshot.setup.filament_preset = m_configured_printer.filaments.front().preset;
        if (request.plate_type)
            for (WorkspacePlate& plate : m_snapshot.plates)
                if (plate.active)
                    plate.bed_type = *request.plate_type;
        publish(WorkspaceChangeReasons::Settings);
        return CommandResult::success();
    }

    void set_setup_for_testing(std::string process, std::vector<std::string> plates, std::map<std::string, std::string> materials)
    {
        m_process_preset     = std::move(process);
        m_plates             = std::move(plates);
        m_filament_materials = std::move(materials);
    }
    std::vector<std::string> m_plates;
    std::map<std::string, std::string> m_filament_materials;
    bool m_process_dirty{false};
    bool m_process_incompatible_after_printer{false};
    // A printer preset's nozzle sizes, when they differ from the one in use.
    std::map<std::string, std::vector<double>> m_printer_nozzles;
    std::uint32_t setup_applies{0};
    void set_configured_printer_for_testing(ConfiguredPrinter printer) { m_configured_printer = std::move(printer); }
    ConfiguredPrinter m_configured_printer;

    std::set<std::string> m_region_artifacts, m_unbound_regions;
    // A project file becomes a fresh session holding one object named after
    // it; what Orca said while loading it is whatever the test scripted.
    CommandResult open_project(const ProjectOpenRequest& request, LoadReport& report) override
    {
        const std::filesystem::path target = std::filesystem::u8path(request.path);
        if (!request.new_project && (!target.is_absolute() || !std::filesystem::is_regular_file(target)))
            return CommandResult::failure(WorkspaceError::InvalidArgument, "Open an absolute path to a file that exists");
        ++opens;
        last_open = request;
        WorkspaceSnapshot next;
        next.setup.project_name = request.new_project ? (request.name.empty() ? "Untitled" : request.name) : target.stem().u8string();
        if (target.extension() == ".3mf") next.setup.project_path = request.path;
        WorkspacePlate plate;
        plate.id     = PlateId(ProjectSessionId(m_session.value() + 1), 1);
        plate.name   = "Plate 1";
        plate.active = true;
        if (!request.new_project) {
            WorkspaceObject object;
            object.id   = ObjectId(ProjectSessionId(m_session.value() + 1), 1);
            object.name = next.setup.project_name;
            object.instances.push_back({});
            plate.objects.push_back(object);
        }
        next.plates       = {plate};
        next.active_plate = plate.id;
        replace_project(std::move(next));
        report = scripted_report(request.path, /*opened=*/true);
        if (on_open_for_testing) on_open_for_testing();
        return CommandResult::success();
    }
    // A test becomes a fresh session holding one object per tile, as Orca's
    // generators make it, with the range the request asked for.
    CommandResult generate_calibration(const CalibrationRequest& asked, CalibrationResult& result) override
    {
        if (const std::string problem = calibration_request_problem(asked); !problem.empty())
            return CommandResult::failure(WorkspaceError::InvalidArgument, problem);
        if (calibration_release_fails)
            return CommandResult::failure(WorkspaceError::Failed, "The app did not generate the test");
        const CalibrationRequest request = with_dialog_defaults(asked);
        ++calibrations;
        last_calibration = request;
        // The generator starts its own new project, as Orca's do; the adapter
        // puts the project's name back.
        WorkspaceSnapshot next;
        next.setup = m_snapshot.setup;
        WorkspacePlate plate;
        plate.id     = PlateId(ProjectSessionId(m_session.value() + 1), 1);
        plate.name   = "Plate 1";
        plate.active = true;
        const std::size_t tiles = request.test == CalibrationTest::Flow ? 2 : 1;
        for (std::size_t index = 0; index < tiles; ++index) {
            WorkspaceObject object;
            object.id   = ObjectId(ProjectSessionId(m_session.value() + 1), index + 1);
            object.name = request.test == CalibrationTest::Flow ? "flowrate_" + std::to_string(index) : "test";
            object.instances.push_back({});
            plate.objects.push_back(object);
            result.objects.push_back(object.id);
            result.object_names.push_back(object.name);
        }
        // The steps the print holds, as the adapter reports them; a flow
        // test's tiles need none.
        if (request.test != CalibrationTest::Flow) {
            CalibrationSteps steps;
            const bool temperature = request.test == CalibrationTest::Temperature;
            steps.test   = temperature ? "temperature" : "pressure_advance";
            steps.method = temperature ? "" : request.method == PressureAdvanceMethod::Line ? "line" :
                                              request.method == PressureAdvanceMethod::Pattern ? "pattern" : "tower";
            steps.start  = request.start.value_or(0);
            steps.end    = request.end.value_or(0);
            steps.step   = temperature ? double(kTemperatureTowerStep) : request.step.value_or(0);
            plate.calibration = steps;
        }
        next.plates       = {plate};
        next.active_plate = plate.id;
        replace_project(std::move(next));
        result.project_name = m_snapshot.setup.project_name;
        result.plate        = plate.id;
        if (request.test != CalibrationTest::Flow) {
            result.start = request.start;
            result.end   = request.end;
            result.step  = request.test == CalibrationTest::Temperature ? double(kTemperatureTowerStep) : *request.step;
        }
        result.messages = m_load_messages;
        return CommandResult::success();
    }
    std::uint32_t      calibrations{0};
    CalibrationRequest last_calibration;
    bool               calibration_release_fails{false};
    ProjectDetails project_details() const override { return m_details; }
    ProjectDetails m_details;
    // What Orca "says" during any load, as the file listener would report it.
    std::vector<OrcaMessage> m_load_messages;
    LoadReport scripted_report(const std::string& path, bool opened) const
    {
        LoadReport report;
        report.started_by_agent = true;
        report.project_opened   = opened;
        report.project_path     = m_snapshot.setup.project_path;
        if (!path.empty()) {
            FileLoadRecord load;
            load.files         = {path};
            load.with_settings = opened;
            load.messages      = m_load_messages;
            report.loads.push_back(std::move(load));
        }
        if (opened)
            report.details = m_details;
        return report;
    }
    void set_load_report_listener(std::function<void(const LoadReport&)> listener) override
    {
        m_load_report_listener = std::move(listener);
    }
    std::function<void(const LoadReport&)> m_load_report_listener;
    // What the host does when a project is replaced under it.
    std::function<void()>     on_open_for_testing;
    ProjectOpenRequest        last_open;
    std::uint32_t             opens{0};

    void set_project_path_for_testing(std::string path, bool dirty)
    {
        m_snapshot.setup.project_path  = std::move(path);
        m_snapshot.setup.project_dirty = dirty;
    }
    void set_printers_for_testing(std::vector<PrinterDevice> printers) { m_printers = std::move(printers); }

    SliceReport slice_report(PlateId plate, const SliceReportRequest& request = {}) const override
    {
        const auto found = m_reports.find(plate.value());
        if (found == m_reports.end())
            return {};
        const auto& sliced = std::find_if(m_snapshot.plates.begin(), m_snapshot.plates.end(),
                                          [&plate](const WorkspacePlate& candidate) { return candidate.id == plate; });
        // A fixture cannot describe a report for a plate that is not sliced, or
        // one whose slice is being replaced: the real adapter refuses both.
        if (sliced == m_snapshot.plates.end() || !sliced->sliced || m_snapshot.slicing.running)
            return {};
        // Only the checks a caller asked for are computed.
        SliceReport report = found->second;
        if (!request.supports) report.supports.reset();
        if (!request.seams) report.seams.reset();
        if (!request.first_layer) report.first_layer.reset();
        if (!request.islands) report.islands.reset();
        last_slice_request = request;
        return report;
    }

    void set_slice_report_for_testing(PlateId plate, SliceReport report)
    {
        report.valid      = true;
        m_reports[plate.value()] = std::move(report);
    }

    // What the owner reports while a run is in flight, and when it ends.
    // A run that slices leaves `warnings_after_slice` on its plate.
    void finish_slice_for_testing(bool sliced)
    {
        const auto plate            = m_snapshot.slicing.plate;
        m_snapshot.slicing          = {};
        if (plate)
            for (WorkspacePlate& candidate : m_snapshot.plates)
                if (candidate.id == *plate) {
                    candidate.sliced         = sliced;
                    candidate.slice_warnings = sliced ? warnings_after_slice : std::nullopt;
                    if (sliced)
                        candidate.slice_failure.reset();
                }
        publish(WorkspaceChangeReasons::Slicing);
    }
    std::optional<SliceWarnings> warnings_after_slice;

    // A slice of the plate that finished with these warnings, as the person's
    // Slice press leaves it.
    void set_plate_warnings_for_testing(PlateId id, std::optional<SliceWarnings> warnings)
    {
        for (WorkspacePlate& plate : m_snapshot.plates)
            if (plate.id == id) {
                plate.sliced         = true;
                plate.slice_warnings = std::move(warnings);
                publish(WorkspaceChangeReasons::Slicing);
                return;
            }
    }

    std::uint32_t slice_starts{0};
    std::map<std::uint64_t, SliceReport> m_reports;
    std::map<PresetKind, std::vector<PresetEntry>> m_presets;
    std::vector<PrinterDevice> m_printers;

    // slice changes what consumers may say about the plate, so it has to
    // advance the revision. The Orca adapter matches this by listening to
    // EVT_SLICE_STATUS_CHANGED -- it did not, once, and the setup card kept
    // reporting "not sliced yet" after a successful slice.
    void set_plate_sliced(PlateId id, bool sliced)
    {
        for (WorkspacePlate& plate : m_snapshot.plates)
            if (plate.id == id && plate.sliced != sliced) {
                plate.sliced = sliced;
                publish(WorkspaceChangeReasons::Slicing);
                return;
            }
    }

    // Fixtures describe a slice by its estimate; snapshot() still drops it if
    // the plate is not sliced, so a test cannot invent an impossible state.
    void set_plate_estimate_for_testing(PlateId id, std::optional<SliceEstimate> estimate,
                                        EstimateStatus status = EstimateStatus::Current,
                                        std::string invalidated_by = {})
    {
        for (WorkspacePlate& plate : m_snapshot.plates)
            if (plate.id == id) {
                plate.estimate        = std::move(estimate);
                plate.estimate_status = status;
                plate.invalidated_by  = std::move(invalidated_by);
                publish(WorkspaceChangeReasons::Slicing);
                return;
            }
    }

    void set_unsupported_selection()
    {
        if (m_snapshot.selection_status == SelectionStatus::Unsupported)
            return;
        m_snapshot.selection_status = SelectionStatus::Unsupported;
        m_snapshot.selected_objects.clear();
        publish(WorkspaceChangeReasons::Selection);
    }

    // Produces a safe-to-queue delivery after advancing the committed revision.
    // It is used to prove that delayed delivery cannot outlive the workspace.
    WorkspaceChangeDelivery queue_change(WorkspaceChangeReasons reasons)
    {
        m_changes.merge(reasons);
        return m_changes.commit(m_session);
    }

    // One of the app's dialogs opens: the newest tool call listener open
    // now answers it, as the innermost does in the app; with none, it is
    // shown to the person and no call lists it.
    void dialog_opened(OrcaMessage message)
    {
        if (!m_dialog_listeners.empty())
            m_dialog_listeners.rbegin()->second.push_back(std::move(message));
    }

protected:
    std::uint64_t open_tool_call_dialogs() override
    {
        m_dialog_listeners[++m_next_dialog_listener];
        return m_next_dialog_listener;
    }
    std::vector<OrcaMessage> close_tool_call_dialogs(std::uint64_t token) override
    {
        std::vector<OrcaMessage> answered = std::move(m_dialog_listeners.at(token));
        m_dialog_listeners.erase(token);
        return answered;
    }

private:
    static ProjectSessionId next_session()
    {
        static std::uint64_t next_value = 0;
        return ProjectSessionId(++next_value);
    }

    static std::string fresh_auxiliary_dir()
    {
        static std::uint64_t next_dir = 0;
        for (int attempt = 0; attempt < 10; ++attempt) {
            const auto nonce = std::chrono::high_resolution_clock::now().time_since_epoch().count();
            const std::filesystem::path dir =
                std::filesystem::temp_directory_path() /
                ("jusprin-fake-workspace-" + std::to_string(nonce) + "-" + std::to_string(++next_dir));
            std::error_code error;
            if (std::filesystem::create_directory(dir, error))
                return dir.string();
            if (error && error != std::errc::file_exists)
                throw std::runtime_error("Unable to create a fake-workspace directory: " + error.message());
        }
        throw std::runtime_error("Unable to allocate a unique fake-workspace directory");
    }

    static nlohmann::json snapshot_to_json(const WorkspaceSnapshot& snapshot)
    {
        nlohmann::json plates = nlohmann::json::array();
        for (const WorkspacePlate& plate : snapshot.plates) {
            nlohmann::json objects = nlohmann::json::array();
            for (const WorkspaceObject& object : plate.objects) {
                nlohmann::json instances = nlohmann::json::array();
                for (const ObjectTransform& transform : object.instances)
                    instances.push_back(nlohmann::json{{"position", transform.position},
                                                       {"rotation", transform.rotation},
                                                       {"scale", transform.scale}});
                objects.push_back(nlohmann::json{{"id", object.id.value()}, {"name", object.name},
                                                 {"instances", std::move(instances)}});
            }
            plates.push_back(nlohmann::json{{"id", plate.id.value()}, {"name", plate.name}, {"active", plate.active},
                                            {"sliced", plate.sliced}, {"objects", std::move(objects)}});
        }
        return nlohmann::json{{"setup", nlohmann::json{{"projectName", snapshot.setup.project_name},
                                                       {"printerPreset", snapshot.setup.printer_preset},
                                                       {"filamentPreset", snapshot.setup.filament_preset}}},
                              {"plates", std::move(plates)}};
    }

    void install_snapshot(WorkspaceSnapshot snapshot)
    {
        m_snapshot = std::move(snapshot);
        m_snapshot.session = m_session;
        for (WorkspacePlate& plate : m_snapshot.plates) {
            plate.id = PlateId(m_session, plate.id.value());
            for (WorkspaceObject& object : plate.objects)
                object.id = ObjectId(m_session, object.id.value());
        }
        if (m_snapshot.active_plate)
            m_snapshot.active_plate = PlateId(m_session, m_snapshot.active_plate->value());
        for (ObjectId& id : m_snapshot.selected_objects)
            id = ObjectId(m_session, id.value());
    }

    const WorkspaceObject* find_object(ObjectId id) const
    {
        for (const WorkspacePlate& plate : m_snapshot.plates)
            for (const WorkspaceObject& object : plate.objects)
                if (object.id == id)
                    return &object;
        return nullptr;
    }

    template<class Fn> void for_each_object(ObjectId id, Fn&& fn)
    {
        for (WorkspacePlate& plate : m_snapshot.plates)
            for (WorkspaceObject& object : plate.objects)
                if (object.id == id)
                    fn(object);
    }

    std::string object_name(ObjectId id) const
    {
        for (const WorkspacePlate& plate : m_snapshot.plates)
            for (const WorkspaceObject& object : plate.objects)
                if (object.id == id)
                    return object.name;
        return {};
    }

    CommandResult validate(ObjectId id) const
    {
        if (!id)
            return CommandResult::failure(WorkspaceError::InvalidId, "Object ID is invalid");
        if (id.session() != m_session)
            return CommandResult::failure(WorkspaceError::StaleId, "Object ID belongs to an earlier project session");
        if (find_object(id) != nullptr)
            return CommandResult::success();
        return CommandResult::failure(m_known_object_ids.count(id) > 0 ? WorkspaceError::StaleId : WorkspaceError::NotFound,
                                      "Object does not exist in the current project session");
    }

    // Like OrcaSlicer's take_snapshot: the step is recorded, and reported to
    // the change log, before the action changes anything.
    void save_undo(std::string name)
    {
        m_undo.emplace_back(m_snapshot);
        m_undo_names.push_back(name);
        m_redo.clear();
        m_redo_names.clear();
        publish_edit({EditKind::Step, EditActor::Person, std::move(name)});
    }

    void publish_setting_edit(const std::string& key, const std::string& before, const std::string& after)
    {
        const auto definition = std::find_if(m_settings.definitions.begin(), m_settings.definitions.end(),
                                             [&](const auto& candidate) { return candidate.key == key; });
        publish_edit({EditKind::Setting, EditActor::Person,
                      definition == m_settings.definitions.end() ? key : definition->label, before, after,
                      m_process_preset, key});
    }

    void remember_ids()
    {
        for (const WorkspacePlate& plate : m_snapshot.plates)
            for (const WorkspaceObject& object : plate.objects) {
                m_known_object_ids.insert(object.id);
                m_last_object_id = std::max(m_last_object_id, object.id.value());
            }
    }

    static WorkspaceChangeReasons changes_between(const WorkspaceSnapshot& before, const WorkspaceSnapshot& after)
    {
        WorkspaceChangeReasons reasons = WorkspaceChangeReasons::None;

        using Content = std::map<ObjectId, std::string>;
        using Transforms = std::map<ObjectId, std::vector<ObjectTransform>>;
        auto content_of = [](const WorkspaceSnapshot& value) {
            Content result;
            for (const WorkspacePlate& plate : value.plates)
                for (const WorkspaceObject& object : plate.objects)
                    result[object.id] = object.name;
            return result;
        };
        auto transforms_of = [](const WorkspaceSnapshot& value) {
            Transforms result;
            for (const WorkspacePlate& plate : value.plates)
                for (const WorkspaceObject& object : plate.objects)
                    result[object.id] = object.instances;
            return result;
        };
        auto plates_of = [](const WorkspaceSnapshot& value) {
            std::vector<std::pair<PlateId, std::string>> result;
            for (const WorkspacePlate& plate : value.plates)
                result.emplace_back(plate.id, plate.name);
            return result;
        };

        if (content_of(before) != content_of(after))
            reasons |= WorkspaceChangeReasons::Contents;
        if (transforms_of(before) != transforms_of(after))
            reasons |= WorkspaceChangeReasons::Transform;
        if (before.selection_status != after.selection_status || before.selected_objects != after.selected_objects)
            reasons |= WorkspaceChangeReasons::Selection;
        if (before.active_plate != after.active_plate || plates_of(before) != plates_of(after))
            reasons |= WorkspaceChangeReasons::Plates;
        return reasons;
    }

    void publish(WorkspaceChangeReasons reasons)
    {
        m_changes.merge(reasons);
        WorkspaceChangeDelivery delivery = m_changes.commit(m_session);
        delivery.deliver();
    }

    ProjectSessionId              m_session;
    mutable std::string           m_auxiliary_dir;
    WorkspaceSnapshot             m_snapshot;
    ProjectOutline                m_outline;
    std::vector<PlateAction>      m_plate_actions;
    std::vector<ObjectAction>     m_object_actions;
    std::vector<WorkspaceSnapshot> m_undo;
    std::vector<WorkspaceSnapshot> m_redo;
    std::vector<std::string>       m_undo_names;
    std::vector<std::string>       m_redo_names;
    std::set<ObjectId>             m_known_object_ids;
    std::uint64_t                  m_last_object_id{0};
    WorkspaceChangeHub             m_changes;
    FakeSettings                   m_settings;
    bool                           m_settings_available{true};
    bool                           m_preview_refuses_without_issue{false};
    std::string                    m_process_preset{"Fixture process"};
    std::string                    m_currency{"USD"};
    std::map<std::uint64_t, std::vector<OrcaMessage>> m_dialog_listeners;
    std::uint64_t                                     m_next_dialog_listener{0};
};

} // namespace Slic3r::GUI::JusPrin::Workspace
