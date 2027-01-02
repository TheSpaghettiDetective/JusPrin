#include "libslic3r/AppConfig.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/miniz_extension.hpp"
#include "libslic3r/Thread.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/libslic3r.h"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_Geometry.hpp"
#include "slic3r/GUI/GUI_Init.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/JusPrin/CanvasPresentationController.hpp"
#include "slic3r/GUI/JusPrin/Workspace/DialogListeners.hpp"
#include "slic3r/GUI/JusPrin/Workspace/SkippedConfirmations.hpp"
#include "slic3r/GUI/JusPrin/Workspace/OrcaWorkspaceAdapter.hpp"
#include "slic3r/GUI/JusPrin/Workspace/ProjectOutline.hpp"
#include "slic3r/GUI/JusPrin/Workspace/ProjectVersionStore.hpp"
#include "slic3r/GUI/JusPrin/Workspace/StoredFormat.hpp"
#include "slic3r/GUI/JusPrin/Workspace/Workspace.hpp"
#include "slic3r/GUI/JusPrin/Agent/AgentWebView.hpp"
#include "slic3r/GUI/Widgets/ProgressDialog.hpp"
#include "slic3r/GUI/JusPrin/Home/HomeWebView.hpp"
#include "slic3r/GUI/JusPrin/Home/OrcaHomeBackend.hpp"
#include "slic3r/GUI/JusPrin/Shell/AgentPane.hpp"
#include "slic3r/GUI/JusPrin/Shell/ShellController.hpp"
#include "slic3r/GUI/JusPrin/Shell/SetupCommands.hpp"
#include "slic3r/GUI/JusPrin/Workspace/OrcaSettingDefinitions.hpp"
#include "slic3r/GUI/JusPrin/Workspace/SettingsSupport.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/format.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include <wx/app.h>
#include <wx/colour.h>
#include <wx/event.h>
#include <wx/eventfilter.h>
#include <wx/string.h>

#include <boost/any.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/filesystem.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = boost::filesystem;

namespace Slic3r::GUI::JusPrin::Workspace {
namespace {

using ::Slic3r::GUI::JusPrin::CanvasPresentationController;

struct HarnessState
{
    enum class Mode { Automated, ManualStock, ManualJusPrin, CrashWrite, CrashVerify };

    std::atomic<int>  result{-1};
    std::atomic<bool> stop{false};
    std::shared_ptr<void> runner;
    std::chrono::steady_clock::time_point deadline{std::chrono::steady_clock::now() + std::chrono::seconds(300)};
    Mode mode{Mode::Automated};
    std::filesystem::path crash_root;
    std::string crash_stage;
};

// The saved projects as they are on disk now, not as the app last read them
// in the background.
std::optional<std::vector<ProjectAutosave::ManagedProject>> read_saved_projects(ProjectAutosave& autosave)
{
    autosave.read_projects_now();
    return autosave.projects();
}

std::size_t object_count(const WorkspaceSnapshot& snapshot)
{
    std::set<ObjectId> ids;
    for (const WorkspacePlate& plate : snapshot.plates)
        for (const WorkspaceObject& object : plate.objects)
            ids.emplace(object.id);
    return ids.size();
}

const WorkspaceObject* find_object(const WorkspaceSnapshot& snapshot, ObjectId id)
{
    for (const WorkspacePlate& plate : snapshot.plates)
        for (const WorkspaceObject& object : plate.objects)
            if (object.id == id)
                return &object;
    return nullptr;
}

bool same_ids(const WorkspaceSnapshot& lhs, const WorkspaceSnapshot& rhs)
{
    if (lhs.session != rhs.session || lhs.active_plate != rhs.active_plate || lhs.plates.size() != rhs.plates.size())
        return false;
    for (std::size_t plate_index = 0; plate_index < lhs.plates.size(); ++plate_index) {
        const WorkspacePlate& left_plate = lhs.plates[plate_index];
        const WorkspacePlate& right_plate = rhs.plates[plate_index];
        if (left_plate.id != right_plate.id || left_plate.objects.size() != right_plate.objects.size())
            return false;
        for (std::size_t object_index = 0; object_index < left_plate.objects.size(); ++object_index)
            if (left_plate.objects[object_index].id != right_plate.objects[object_index].id)
                return false;
    }
    return true;
}

class Scenario final : public std::enable_shared_from_this<Scenario>
{
public:
    Scenario(GUI_App& app, std::shared_ptr<HarnessState> state) : m_app(app), m_state(std::move(state)) {}

    void start()
    {
        try {
            if (m_state->mode == HarnessState::Mode::CrashWrite || m_state->mode == HarnessState::Mode::CrashVerify) {
                verify_crash_publication();
                return;
            }
            if (m_state->mode != HarnessState::Mode::Automated) {
                setup_manual_canvas();
                return;
            }
            setup_and_run_commands();
            if (m_finished)
                return;
            // The move is observed through events queued behind others, as many
            // turns of the event loop later as there are of those.
            wait_until([this] { return transform_event_count() > m_transform_events_before; }, 10000,
                       [self = shared_from_this()](bool) { self->verify_committed_transform(); });
        } catch (const std::exception& error) {
            fail(std::string("exception: ") + error.what());
        } catch (...) {
            fail("unknown exception");
        }
    }

    void verify_crash_publication()
    {
        m_plater = m_app.plater();
        check(m_plater != nullptr, "crash_plater_ready");
        if (!m_plater) return;
        check(m_plater->new_project(true, true) != wxID_CANCEL, "crash_new_project");
        if (m_state->mode == HarnessState::Mode::CrashWrite) {
            const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
            check(m_plater->load_files(std::vector<boost::filesystem::path>{cube},
                  LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false).size() == 1,
                  "crash_cube_loaded");
            if (!m_plater->canvas3D()->is_initialized()) {
                fail("crash fixture canvas did not initialize OpenGL");
                return;
            }
            ProjectVersionStore store(m_state->crash_root, "p-crash");
            const auto capture = [this, &store](std::uint64_t revision) {
                const std::string id = ProjectVersionStore::new_id();
                const auto metadata = store.pending_metadata_path(id);
                check(m_plater->export_3mf(fs::path(metadata.string()), SaveStrategy::Backup | SaveStrategy::Silence) >= 0,
                      "crash_metadata_captured");
                return store.freeze(m_plater->model(), id, revision,
                    nlohmann::json{{"project", {{"projectId", "p-crash"}}}, {"attachments", nlohmann::json::array()},
                                   {"draft", revision == 2 ? "after" : "before"}}.dump(), "", "crash-test");
            };
            store.publish(capture(1));
            check(m_plater->duplicate_object(0) == 1, "crash_second_object_created");
            auto second = capture(2);
            const auto stage = m_state->crash_stage;
            store.set_publish_stage_hook([stage](ProjectVersionStore::PublishStage reached) {
                const bool selected = (stage == "resources" && reached == ProjectVersionStore::PublishStage::ResourcesDurable) ||
                    (stage == "version" && reached == ProjectVersionStore::PublishStage::VersionPublished) ||
                    (stage == "head" && reached == ProjectVersionStore::PublishStage::HeadPublished);
                if (selected) std::_Exit(93);
            });
            store.publish(std::move(second));
            fail("publication did not reach the selected crash stage");
            return;
        }
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        check(m_plater->load_files(std::vector<boost::filesystem::path>{cube},
              LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false).size() == 1 &&
              m_plater->canvas3D()->is_initialized(), "crash_verifier_canvas_ready");
        m_plater->reset();
        ProjectVersionStore reopened(m_state->crash_root, "p-crash");
        const auto history = reopened.history();
        const bool committed = m_state->crash_stage == "head";
        check(history.size() == (committed ? 2u : 1u), "crash_committed_history_visible");
        if (!history.empty()) {
            check(reopened.head_id() == history.back().id, "crash_head_matches_history");
            const auto materialized = reopened.materialize(reopened.head_id());
            check(nlohmann::json::parse(materialized.semantic_state).value("draft", "") == "after",
                  "crash_current_document_independent_of_model_head");
            m_plater->reset();
            const auto loaded = m_plater->load_files({fs::path(materialized.metadata.string()),
                                                      fs::path(materialized.absent_original.string())},
                                                     LoadStrategy::Restore, false);
            check(loaded.size() == (committed ? 2u : 1u) &&
                  m_plater->model().objects.size() == (committed ? 2u : 1u), "crash_recovered_model_complete");
            const int released = m_plater->new_project(true, true);
            if (released == wxID_CANCEL)
                if (auto* shell = Slic3r::GUI::JusPrin::installed_shell(); shell && shell->autosave())
                    std::cerr << "HARNESS RECOVERY CLOSE ERROR " << shell->autosave()->error() << '\n';
            check(released != wxID_CANCEL, "crash_recovered_project_released");
            reopened.remove_materialization(materialized);
        }
        const auto root = m_state->crash_root / "p-crash";
        check(std::filesystem::is_empty(root / "pending"), "crash_pending_work_removed");
        check(std::distance(std::filesystem::directory_iterator(root / "resources"),
                            std::filesystem::directory_iterator()) == (committed ? 2 : 1),
              "crash_orphan_resource_removed");
        finish();
    }

private:
    void verify_process_settings()
    {
        struct DialogProbe : UnansweredDialogObserver {
            int count{0};
            int Enter(wxDialog*) override { ++count; return wxID_CANCEL; }
        } dialogs;
        dialogs.Register();
        auto* tab = m_app.get_tab(Preset::TYPE_PRINT);
        auto& prints = m_app.preset_bundle->prints;
        const DynamicPrintConfig original = prints.get_edited_preset().config;
        const auto start = m_workspace->snapshot();
        const auto revision = start.revision;
        auto search = m_workspace->search_settings({"layer_height"});
        check(!search.error && search.items.front().key == "layer_height", "settings_real_metadata_search");
        check(search.items.front().description == print_config_def.get("layer_height")->tooltip, "settings_metadata_owned_by_orca");
        for (const auto& key : Preset::print_options()) {
            if (!print_config_def.get(key)) continue;
            const auto read = m_workspace->read_settings({key});
            check(read.items.size() == 1 && read.items[0].value == original.option(key)->serialize(), "settings_read_definition_" + key);
        }
        const auto unknown = m_workspace->read_settings({"layer_heigt", "nozzle_diameter"});
        check(unknown.issues.size() == 2 && unknown.issues[0].code == "unknown_setting" &&
              unknown.issues[1].code == "unsupported_scope", "settings_real_unknown_and_scope");
        SettingsPatch patch{{{"layer_height", "0.16"}, {"wall_loops", "4"}, {"sparse_infill_density", "25%"},
            {"sparse_infill_pattern", "gyroid"}, {"top_shell_layers", "7"}, {"bottom_shell_layers", "6"}, {"brim_width", "8"}}};
        const auto preview = m_workspace->preview_settings(patch);
        for (const auto& issue : preview.issues) std::cerr << "SETTINGS ISSUE " << issue.key << ' ' << issue.message << '\n';
        check(preview.valid, "settings_real_preview_valid");
        check(current_values_equal(original, prints.get_edited_preset().config), "settings_preview_does_not_mutate");
        check(m_workspace->snapshot().revision == revision, "settings_preview_publishes_no_event");
        SettingsPreview applied;
        const auto before_events = m_changes.size();
        const auto result = m_workspace->apply_settings(patch, previewed_changes(preview), applied);
        check(result.succeeded(), "settings_apply_before_process_page_shown");
        check(m_changes.size() == before_events + 1 && m_changes.back().reasons == WorkspaceChangeReasons::Settings,
            "settings_batch_one_event");
        check(m_workspace->snapshot().revision == revision + 1, "settings_batch_one_revision");
        check(m_workspace->snapshot().setup.process_preset_dirty && tab->current_preset_is_dirty(), "settings_preset_dirty_indicator");
        check(m_workspace->snapshot().can_undo == start.can_undo && m_workspace->snapshot().can_redo == start.can_redo, "settings_outside_project_undo");
        for (const auto& change : applied.changes)
            check(prints.get_edited_preset().config.option(change.key)->serialize() == change.after, "settings_real_value_" + change.key);
        SettingsPatch inverse;
        for (const auto& change : applied.changes) inverse.changes[change.key] = change.before;
        check(m_workspace->apply_settings(inverse, previewed_changes(m_workspace->preview_settings(inverse)), applied).succeeded(), "settings_inverse_applies");
        check(current_values_equal(original, prints.get_edited_preset().config), "settings_inverse_restores_every_key");

        for (const auto& value : {"0", "999", "0.2junk", "NaN"}) {
            const SettingsPatch invalid{{{"layer_height", value}, {"wall_loops", "4"}}};
            const auto preview_bad = m_workspace->preview_settings(invalid);
            check(!preview_bad.valid && preview_bad.issues.front().code == "invalid_setting_value", "settings_reject_invalid_height_" + std::string(value));
            check(m_workspace->apply_settings(invalid, {}, applied).error == WorkspaceError::InvalidSettings, "settings_invalid_batch_atomic");
            check(current_values_equal(original, prints.get_edited_preset().config), "settings_invalid_batch_changes_nothing");
        }
        check(m_workspace->preview_settings({{{"sparse_infill_density", "101%"}}}).issues.front().code == "invalid_setting_value",
              "settings_percent_bounds_use_percent_units");
        auto& config = prints.get_edited_preset().config;
        auto& printer = m_app.preset_bundle->printers.get_edited_preset().config;
        const auto old_max = printer.option("max_layer_height")->clone();
        printer.set_key_value("max_layer_height", new ConfigOptionFloats({0.3}));
        const SettingsPatch maximum{{{"layer_height", "0.3"}}};
        check(m_workspace->preview_settings(maximum).valid, "settings_accept_printer_maximum");
        check(m_workspace->apply_settings(maximum, previewed_changes(m_workspace->preview_settings(maximum)), applied).succeeded(), "settings_apply_printer_maximum");
        tab->load_config(original);
        printer.set_key_value("max_layer_height", old_max);

        config.set_deserialize_strict("seam_slope_type", "external");
        config.set_deserialize_strict("seam_slope_start_height", "0.18");
        const SettingsPatch scarf{{{"layer_height", "0.16"}}};
        check(!m_workspace->preview_settings(scarf).valid, "settings_scarf_conflict_is_blocking");
        check(m_workspace->apply_settings(scarf, {}, applied).error == WorkspaceError::InvalidSettings, "settings_scarf_apply_no_dialog");
        config.set_deserialize_strict("seam_slope_start_height", "150%");
        check(!m_workspace->preview_settings(scarf).valid, "settings_percent_scarf_at_or_above_layer_is_blocking");
        config = original;
        config.set_deserialize_strict("spiral_mode", "1");
        for (const auto& key : {"wall_loops", "top_shell_layers", "sparse_infill_density"}) {
            const SettingsPatch spiral{{{key, "3"}}};
            check(!m_workspace->preview_settings(spiral).valid, "settings_spiral_conflict_" + std::string(key));
            check(m_workspace->apply_settings(spiral, {}, applied).error == WorkspaceError::InvalidSettings, "settings_spiral_apply_no_dialog");
        }
        config = original;
        for (const auto& fixture : std::vector<SettingsPatch>{
                 {{{"ironing_spacing", "0.01"}}}, {{{"support_ironing_spacing", "0.01"}}},
                 {{{"initial_layer_print_height", "0"}}}, {{{"xy_hole_compensation", "3"}}},
                 {{{"xy_contour_compensation", "3"}}}, {{{"elefant_foot_compensation", "2"}}},
                 {{{"infill_lock_depth", "1"}, {"skin_infill_depth", "0.5"}}}}) {
            config = original;
            for (const auto& item : fixture.changes) config.set_deserialize_strict(item.first, item.second);
            const DynamicPrintConfig before_invalid = config;
            const SettingsPatch change{{{"wall_loops", "4"}}};
            const auto refusal = m_workspace->preview_settings(change);
            check(!refusal.valid && refusal.issues.front().code == "incompatible_settings", "settings_preexisting_dialog_guard_" + fixture.changes.begin()->first);
            // The app's own limit goes with the refusal: told only that a
            // value "would open the app's correction dialog", the model had
            // nothing to pick the next value from.
            if (!refusal.issues.empty() && fixture.changes.begin()->first != "infill_lock_depth")
                check(refusal.issues.front().message.find_first_of("0123456789") != std::string::npos &&
                          refusal.issues.front().message.find("correction dialog") == std::string::npos,
                      "settings_dialog_guard_names_its_limit_" + fixture.changes.begin()->first);
            check(m_workspace->apply_settings(change, {}, applied).error == WorkspaceError::InvalidSettings &&
                  current_values_equal(before_invalid, config), "settings_preexisting_dialog_guard_is_atomic");
        }
        config = original;
        const auto support_gap = config.option("support_top_z_distance")->serialize();
        check(m_workspace->apply_settings(scarf, previewed_changes(m_workspace->preview_settings(scarf)), applied).succeeded(), "settings_height_with_support_gap");
        check(config.option("support_top_z_distance")->serialize() == support_gap, "settings_compiled_out_support_gap_rule_does_not_write");
        tab->load_config(original);
        // Exercise the active settings page and its real field, then a silent
        // dependency through Orca's normalizer.
        tab->activate_option("sparse_infill_pattern", "Strength");
        config.set_deserialize_strict("fill_multiline", "3");
        const SettingsPatch multiline{{{"sparse_infill_pattern", "line"}, {"sparse_infill_density", "25%"}}};
        const auto prediction = m_workspace->preview_settings(multiline);
        check(prediction.valid && std::any_of(prediction.dependencies.begin(), prediction.dependencies.end(), [](const auto& c) {
            return c.key == "fill_multiline" && c.after == "1";
        }), "settings_multiline_reset_predicted");
        check(m_workspace->apply_settings(multiline, previewed_changes(prediction), applied).succeeded(), "settings_multiline_apply");
        check(config.opt_int("fill_multiline") == 1, "settings_multiline_actual_reset");
        check(std::any_of(applied.warnings.begin(), applied.warnings.end(), [](const auto& issue) {
            return issue.key == "fill_multiline" && issue.code == "normalized";
        }), "settings_multiline_actual_reported");
        tab->activate_option("wall_loops", "Strength");
        const SettingsPatch walls{{{"wall_loops", "4"}}};
        const auto expected = previewed_changes(m_workspace->preview_settings(walls));
        DynamicPrintConfig gui_edit;
        gui_edit.set_deserialize_strict("wall_loops", "5");
        const auto before_gui_edit = m_changes.size();
        tab->load_config(gui_edit);
        check(m_changes.size() == before_gui_edit + 1 && has_reason(m_changes.back().reasons, WorkspaceChangeReasons::Settings), "settings_gui_edit_one_revision");
        check(m_workspace->apply_settings(walls, expected, applied).error == WorkspaceError::StaleSettings, "settings_gui_edit_invalidates_previewed_values");
        auto* field = tab->get_field("wall_loops");
        check(field && boost::any_cast<int>(field->get_value()) == 5, "settings_native_field_matches_value");
        tab->on_roll_back_value(false);
        check(!m_workspace->snapshot().setup.process_preset_dirty, "settings_native_revert_clears_dirty");
        tab->load_config(original);

        // Saving a preset folds the value in force into it: the delta
        // disappears while nothing in force changes, so the change log must
        // not report a setting change. The save is simulated by writing the
        // value into the selected preset, which is what a save stores.
        tab->load_config(gui_edit);
        const std::string saved_walls = prints.get_selected_preset().config.opt_serialize("wall_loops");
        const std::size_t edits_before_save = m_edits.size();
        prints.get_selected_preset().config.set_deserialize_strict("wall_loops", "5");
        m_plater->notify_project_state_changed(ProjectStateChangeReason::Settings);
        check(std::none_of(m_edits.begin() + static_cast<std::ptrdiff_t>(edits_before_save), m_edits.end(),
                           [](const WorkspaceEdit& edit) { return edit.kind == EditKind::Setting; }),
              "saved_preset_is_not_a_setting_change");
        prints.get_selected_preset().config.set_deserialize_strict("wall_loops", saved_walls);
        tab->load_config(original);
        check(dialogs.count == 0, "settings_no_modal_dialog_reached");
    }

    // The Plates pane's read model against the real Plater: membership comes
    // from the plate list, copy switches from the model, selection from the
    // canvas, and every command ends in the path Orca's own UI takes. The
    // fixture is two objects with one copy each, one per plate.
    void verify_outline(const WorkspaceSnapshot& initial)
    {
        const auto local_override = [](const WorkspaceSnapshot& snapshot, const std::string& key,
                                       const std::string& kind = {}) -> const SetupLocalOverride* {
            if (!snapshot.applied_setup) return nullptr;
            const auto& overrides = snapshot.applied_setup->local_overrides;
            const auto found = std::find_if(overrides.begin(), overrides.end(), [&](const SetupLocalOverride& item) {
                return item.key == key && (kind.empty() || item.kind == kind);
            });
            return found == overrides.end() ? nullptr : &*found;
        };
        check(initial.applied_setup && initial.applied_setup->printable_objects == 1,
              "setup_active_plate_excludes_other_plate_object");
        check(initial.applied_setup->local_overrides.empty(), "setup_clean_object_has_no_local_overrides");
        check(initial.applied_setup->objects.size() == 1 &&
                  initial.applied_setup->objects.front() == m_plater->model().objects.front()->name,
              "setup_names_the_objects_it_covers");

        const ProjectOutline outline = m_workspace->outline();
        check(outline.session == initial.session, "pane_outline_session_agrees");
        check(outline.plates.size() == initial.plates.size() && outline.objects.size() == 2, "pane_outline_lists_fixture");
        check(outline.filament_count >= 1, "pane_outline_counts_a_filament");
        check(outline.can_add_plate == m_plater->can_add_plate(), "pane_outline_reports_orcas_add_plate_condition");

        const auto active = std::count_if(outline.plates.begin(), outline.plates.end(), [](const OutlinePlate& p) { return p.active; });
        check(active == 1 && initial.active_plate &&
                  std::any_of(outline.plates.begin(), outline.plates.end(),
                              [&](const OutlinePlate& p) { return p.active && p.id == *initial.active_plate; }),
              "pane_outline_active_plate_agrees_with_snapshot");

        // Membership must agree with the snapshot's per-plate objects, which
        // are read from the same plate list by a different path.
        bool membership_agrees = true;
        for (const WorkspacePlate& plate : initial.plates) {
            std::set<ObjectId> from_snapshot, from_outline;
            for (const WorkspaceObject& object : plate.objects)
                from_snapshot.insert(object.id);
            for (const PlacedCopy& placed : copies_on_plate(outline, plate.id))
                from_outline.insert(placed.object->id);
            membership_agrees = membership_agrees && from_snapshot == from_outline;
        }
        check(membership_agrees, "pane_outline_membership_agrees_with_snapshot");
        check(copies_off_plate(outline).empty(), "pane_fixture_has_no_off_plate_copy");
        check(summarize_plate(outline, initial.plates.front().id).copies == 1 &&
                  summarize_plate(outline, initial.plates.front().id).objects == 1,
              "pane_summary_of_a_plate_with_one_object");

        const OutlineObject& first = outline.objects.front();
        check(first.copies.size() == 1 && first.copies.front().printable && first.printable, "pane_simple_object_prints");
        check(first.volumes.size() == 1 && first.volumes.front().role == VolumeRole::Part && !has_volume_children(first),
              "pane_simple_object_has_no_children");
        std::cerr << "PANE first object: customization=" << first.customization.any() << " overrides=" << first.customization.setting_overrides
                  << " mesh open=" << first.mesh.open_edges << " repaired=" << first.mesh.repaired_errors << " extruder=" << first.extruder.value_or(0) << '\n';
        check(!first.customization.any() && !first.mesh.any() && first.extruder.value_or(1) == 1,
              "pane_clean_object_has_no_marks");

        const WorkspaceSnapshot before_read = m_workspace->snapshot();
        const ProjectOutline    second_read = m_workspace->outline();
        const WorkspaceSnapshot again       = m_workspace->snapshot();
        check(second_read.objects.front().id == first.id && second_read.objects.front().copies.front().id == first.copies.front().id &&
                  second_read.objects.front().volumes.front().id == first.volumes.front().id && again.revision == before_read.revision,
              "pane_outline_ids_are_stable_and_reading_is_silent");

        // Facts the person chose: a per-object setting, and a filament override.
        ModelObject& model_first = *m_plater->model().objects.front();
        model_first.config.set_key_value("wall_loops", new ConfigOptionInt(5));
        const WorkspaceSnapshot locally_edited = m_workspace->snapshot();
        const SetupLocalOverride* local_walls = local_override(locally_edited, "wall_loops", "object");
        check(local_walls && local_walls->value == "5" && !local_walls->label.empty() && !local_walls->display.empty(),
              "setup_manual_object_setting_has_generic_display_facts");

        // The case the preset-plus-object read gets wrong: a modifier holds a
        // value that neither config has, so that read still answers 5 for the
        // whole plate. The setup must not.
        ModelVolume* modifier = model_first.add_volume(TriangleMesh(model_first.volumes.front()->mesh()),
                                                       ModelVolumeType::PARAMETER_MODIFIER);
        modifier->name = "tab";
        modifier->config.set_key_value("wall_loops", new ConfigOptionInt(7));
        const WorkspaceSnapshot with_modifier = m_workspace->snapshot();
        const SetupLocalOverride* modified_walls = local_override(with_modifier, "wall_loops", "modifier");
        const auto whole_plate_read = m_workspace->read_settings(
            {"wall_loops"}, SettingsTarget{SettingsScope::Object, with_modifier.plates.front().objects.front().id, {}});
        std::cerr << "SETUP modifier: object read=" << (whole_plate_read.items.empty() ? "" : whole_plate_read.items.front().value)
                  << " modifier=" << (modified_walls ? modified_walls->display : "") << '\n';
        check(modified_walls && modified_walls->value == "7" &&
                  modified_walls->target == model_first.name + " / tab" && modified_walls->object == 0,
              "setup_modifier_value_is_local_not_universal");
        model_first.delete_volume(model_first.volumes.size() - 1);

        // A height range that changes walls is a local wall setting, and is
        // not variable layer height.
        ModelConfig& range = model_first.layer_config_ranges[{0.0, 2.0}];
        range.set_key_value("wall_loops", new ConfigOptionInt(3));
        const WorkspaceSnapshot with_range = m_workspace->snapshot();
        const SetupLocalOverride* ranged_walls = local_override(with_range, "wall_loops", "height range");
        check(ranged_walls && ranged_walls->value == "3" && !with_range.applied_setup->variable_layer_height,
              "setup_height_range_is_local_and_not_variable_height");
        model_first.layer_config_ranges.clear();
        check(local_override(m_workspace->snapshot(), "wall_loops", "height range") == nullptr,
              "setup_height_range_clears_with_the_override");
        check(m_workspace->outline().objects.front().customization.setting_overrides == 1 &&
                  m_workspace->outline().objects.front().customization.any(),
              "pane_setting_override_is_customization");
        model_first.config.set_key_value("extruder", new ConfigOptionInt(2));
        const OutlineObject overridden = m_workspace->outline().objects.front();
        check(overridden.extruder == 2 && overridden.customization.setting_overrides == 1,
              "pane_filament_override_is_not_a_setting_override");
        const WorkspaceSnapshot with_filament_override = m_workspace->snapshot();
        const SetupLocalOverride* filament_override = local_override(with_filament_override, "extruder", "object");
        check(filament_override && filament_override->value == "2" && !filament_override->label.empty(),
              "setup_nondefault_filament_slot_is_local");
        model_first.config.erase("extruder");
        model_first.config.erase("wall_loops");

        // A disabled copy is explicit, and the object switch is separate.
        model_first.instances.front()->printable = false;
        check(m_workspace->snapshot().applied_setup && m_workspace->snapshot().applied_setup->printable_objects == 0,
              "setup_disabled_copy_is_not_printable");
        check(!m_workspace->outline().objects.front().copies.front().printable &&
                  summarize_plate(m_workspace->outline(), initial.plates.front().id).wont_print == 1,
              "pane_disabled_copy_wont_print");
        model_first.instances.front()->printable = true;
        model_first.printable = false;
        check(!m_workspace->outline().objects.front().printable &&
                  summarize_plate(m_workspace->outline(), initial.plates.front().id).wont_print == 1,
              "pane_disabled_object_wont_print");
        model_first.printable = true;

        // A copy no plate holds is off the plate; where it sits does not matter.
        model_first.add_instance();
        check(m_workspace->snapshot().applied_setup && m_workspace->snapshot().applied_setup->printable_objects == 1,
              "setup_off_plate_copy_does_not_change_active_scope");
        const ProjectOutline with_loose = m_workspace->outline();
        const auto loose = copies_off_plate(with_loose);
        check(loose.size() == 1 && loose.front().object->id == first.id && with_loose.objects.front().copies.size() == 2,
              "pane_unplaced_copy_is_off_plate");
        check(summarize_plate(with_loose, initial.plates.front().id).copies == 1, "pane_off_plate_copy_is_in_no_summary");
        model_first.delete_last_instance();
        check(copies_off_plate(m_workspace->outline()).empty(), "pane_off_plate_group_clears");

        // Selecting a plate is Orca's plate click: one Plates change, no undo step.
        const WorkspaceSnapshot before_select = m_workspace->snapshot();
        const PlateId inactive = [&] {
            for (const OutlinePlate& plate : m_workspace->outline().plates)
                if (!plate.active) return plate.id;
            return PlateId();
        }();
        check(static_cast<bool>(inactive), "pane_fixture_has_an_inactive_plate");
        const std::size_t changes_before = m_changes.size();
        const std::size_t edits_before   = m_edits.size();
        check(m_workspace->select_plate(inactive).succeeded(), "pane_select_plate");
        check(m_workspace->snapshot().active_plate && *m_workspace->snapshot().active_plate == inactive,
              "pane_select_plate_activates_the_orca_plate");
        check(m_plater->get_partplate_list().get_curr_plate()->id().id == inactive.value(), "pane_select_plate_reached_orca");
        // The setup is the selected plate's: its scope moves with the plate,
        // and it names that plate's object rather than the first in the model.
        const WorkspaceSnapshot on_other_plate = m_workspace->snapshot();
        check(on_other_plate.applied_setup && on_other_plate.applied_setup->plate == inactive &&
                  on_other_plate.applied_setup->objects ==
                      std::vector<std::string>{m_plater->model().objects.back()->name},
              "setup_follows_the_selected_plate");
        check(m_changes.size() > changes_before && has_reason(m_changes.back().reasons, WorkspaceChangeReasons::Plates),
              "pane_select_plate_publishes_a_plates_change");
        check(m_edits.size() == edits_before, "pane_select_plate_is_not_an_edit");
        check(m_workspace->select_plate(inactive).error == WorkspaceError::NoChange, "pane_select_plate_twice_is_no_change");
        check(m_workspace->select_plate(PlateId(initial.session, 987654321)).error == WorkspaceError::NotFound,
              "pane_select_unknown_plate");
        check(m_workspace->select_plate(PlateId(ProjectSessionId(initial.session.value() + 1), inactive.value())).error ==
                  WorkspaceError::StaleId,
              "pane_select_plate_of_another_session");
        check(m_workspace->select_plate(*before_select.active_plate).succeeded(), "pane_select_plate_back");

        // A copy is selected exactly, and the canvas reports the same thing.
        const InstanceId copy_id = m_workspace->outline().objects.front().copies.front().id;
        check(m_workspace->select_copy(copy_id).succeeded(), "pane_select_copy");
        Selection& selection = m_plater->canvas3D()->get_selection();
        check(selection.is_single_full_instance() && selection.get_object_idx() == 0 && selection.get_instance_idx() == 0,
              "pane_select_copy_reached_the_canvas_selection");
        check(m_workspace->outline().selected_copies == std::vector<InstanceId>{copy_id} &&
                  m_workspace->outline().selected_volumes.empty(),
              "pane_selected_copy_is_read_back");
        // Selecting an object is not a change of scope: the setup still
        // describes the whole plate.
        const WorkspaceSnapshot with_selection = m_workspace->snapshot();
        check(with_selection.applied_setup && with_selection.applied_setup->plate == *before_select.active_plate &&
                  with_selection.applied_setup->printable_objects == 1,
              "setup_scope_ignores_object_selection");
        check(m_workspace->select_copy(copy_id).error == WorkspaceError::NoChange, "pane_select_copy_twice_is_no_change");
        check(m_workspace->select_volume(m_workspace->outline().objects.front().volumes.front().id).error ==
                  WorkspaceError::Refused,
              "pane_single_part_volume_is_not_selectable");
        m_plater->deselect_all();
        check(m_workspace->outline().selected_copies.empty(), "pane_canvas_deselect_is_read_back");

        // Add plate is the toolbar's command: one undo step, and undo removes it.
        const std::size_t plates_before = m_workspace->outline().plates.size();
        check(m_workspace->add_plate().succeeded(), "pane_add_plate");
        check(m_workspace->outline().plates.size() == plates_before + 1 && m_workspace->outline().plates.back().active,
              "pane_add_plate_adds_and_activates");
        check(m_workspace->snapshot().can_undo, "pane_add_plate_is_undoable");
        check(m_workspace->undo().succeeded() && m_workspace->outline().plates.size() == plates_before, "pane_add_plate_undo");
        check(m_workspace->redo().succeeded() && m_workspace->outline().plates.size() == plates_before + 1, "pane_add_plate_redo");
        check(m_workspace->undo().succeeded() && m_workspace->outline().plates.size() == plates_before, "pane_add_plate_undone_again");
        check(m_workspace->select_plate(*before_select.active_plate).error == WorkspaceError::NoChange ||
                  m_workspace->snapshot().active_plate == before_select.active_plate,
              "pane_fixture_restored");
    }

    // Filament and printer settings, by preset name: an unsaved change to the
    // preset being edited, a save in place, a copy of a preset Orca ships
    // that takes its place, and a saved printer the project does not use,
    // all through Orca's own tabs and files, with no dialog.
    void verify_preset_settings()
    {
        struct DialogProbe : UnansweredDialogObserver {
            int count{0};
            int Enter(wxDialog*) override { ++count; return wxID_CANCEL; }
        } dialogs;
        dialogs.Register();
        PresetBundle&     bundle   = *m_app.preset_bundle;
        PresetCollection& printers = bundle.printers;
        PresetCollection& filaments = bundle.filaments;
        SettingsPreview   applied;
        const auto expected = [this](const SettingsPatch& patch) { return previewed_changes(m_workspace->preview_settings(patch)); };
        const auto refused = [this](const SettingsPatch& patch, const std::string& code) {
            const auto issues = m_workspace->preview_settings(patch).issues;
            return std::any_of(issues.begin(), issues.end(), [&code](const SettingIssue& issue) { return issue.code == code; });
        };

        const std::string printer = printers.get_selected_preset_name();
        const SettingsTarget in_use{SettingsScope::Printer, {}, printer};
        const auto read = m_workspace->read_settings({"machine_start_gcode", "host_type"}, in_use);
        check(!read.error && read.preset == printer && read.items.size() == 2 &&
                  read.items[0].value == printers.get_edited_preset().config.opt_serialize("machine_start_gcode") &&
                  read.items[0].definition.writable && !read.items[1].definition.writable,
              "preset_settings_read_printer_by_name");
        const auto label = m_workspace->read_settings({"machine_start_gcode"}, {SettingsScope::Printer, {}, printer + " (label)"});
        check(label.error && label.error->code == "unknown_preset", "preset_settings_label_is_not_a_name");

        // A 3MF can select a preset the person's list hides. One the project
        // uses is still named by a call; one it does not use is not.
        const auto unused = std::find_if(filaments.begin(), filaments.end(), [&](const Preset& preset) {
            return preset.is_visible && preset.name != filaments.get_selected_preset_name() &&
                   std::find(bundle.filament_presets.begin(), bundle.filament_presets.end(), preset.name) == bundle.filament_presets.end();
        });
        check(unused != filaments.end(), "preset_settings_hidden_fixture_has_an_unused_filament");
        if (unused != filaments.end()) {
            const std::string    project_filament = bundle.filament_presets.front();
            const SettingsTarget unused_target{SettingsScope::Filament, {}, unused->name};
            check(!m_workspace->read_settings({"nozzle_temperature"}, unused_target).error, "preset_settings_visible_unused_filament_read");

            const std::string process = bundle.prints.get_selected_preset_name();
            Preset* const hidden[] = {filaments.find_preset(project_filament, false), printers.find_preset(printer, false),
                                      bundle.prints.find_preset(process, false), &*unused};
            for (Preset* preset : hidden)
                preset->is_visible = false;
            PrinterSetupRequest same;
            same.printer_preset   = printer;
            same.process_preset   = process;
            same.filament_presets = std::vector<std::string>{project_filament};
            const auto same_preview = m_workspace->preview_printer_setup(same);
            check(same_preview.valid && same_preview.issues.empty(), "printer_setup_hidden_presets_in_use_valid");
            // A hidden filament of the person's own is unknown; one the app
            // ships is offered, and adding it puts it in the list.
            PrinterSetupRequest other;
            other.filament_presets = std::vector<std::string>{unused->name};
            const auto other_preview = m_workspace->preview_printer_setup(other);
            if (unused->is_system)
                check(other_preview.valid && other_preview.added_filaments == std::vector<std::string>{unused->name},
                      "printer_setup_hidden_shipped_filament_added");
            else
                check(!other_preview.valid && !other_preview.issues.empty() && other_preview.issues.front().code == "unknown_preset",
                      "printer_setup_hidden_unused_filament_unknown");
            const auto filament_read = m_workspace->read_settings({"nozzle_temperature"}, {SettingsScope::Filament, {}, project_filament});
            check(!filament_read.error && filament_read.preset == project_filament && filament_read.items.size() == 1,
                  "preset_settings_hidden_project_filament_read");
            check(!m_workspace->read_settings({"nozzle_diameter"}, in_use).error, "preset_settings_hidden_selected_printer_read");
            const auto unused_read = m_workspace->read_settings({"nozzle_temperature"}, unused_target);
            check(unused_read.error && unused_read.error->code == "unknown_preset" &&
                      std::find(unused_read.error->suggestions.begin(), unused_read.error->suggestions.end(), unused->name) ==
                          unused_read.error->suggestions.end(),
                  "preset_settings_hidden_unused_filament_unknown");
            for (Preset* preset : hidden)
                preset->is_visible = true;
        }

        // A filament OrcaSlicer ships for this printer that is not in the
        // person's filament list: presets_list offers it after their own,
        // and printer_setup adds it to the list and selects it.
        {
            const auto shipped = std::find_if(filaments.begin(), filaments.end(), [](const Preset& preset) {
                return preset.is_system && !preset.is_default && !preset.is_visible && preset.is_compatible;
            });
            check(shipped != filaments.end(), "printer_setup_fixture_has_a_shipped_filament_not_set_up");
            if (shipped != filaments.end()) {
                const std::string name = shipped->name;
                const auto        found = m_workspace->list_presets({PresetKind::Filament, name, true, 25, {}});
                check(std::any_of(found.items.begin(), found.items.end(),
                                  [&name](const PresetEntry& entry) { return entry.name == name && !entry.set_up; }),
                      "presets_list_offers_a_shipped_filament_not_set_up");
                const auto all = m_workspace->list_presets({PresetKind::Filament, {}, true, 25, {}});
                check(!all.items.empty() && all.items.front().set_up &&
                          std::is_partitioned(all.items.begin(), all.items.end(), [](const PresetEntry& entry) { return entry.set_up; }),
                      "presets_list_lists_the_persons_filaments_first");

                const std::string   before = bundle.filament_presets.front();
                PrinterSetupRequest add;
                add.filament_presets = std::vector<std::string>{name};
                const auto preview   = m_workspace->preview_printer_setup(add);
                check(preview.valid && preview.added_filaments == std::vector<std::string>{name}, "printer_setup_preview_adds_a_shipped_filament");
                PrinterSetupPreview added;
                const bool          applied_ok = m_workspace->apply_printer_setup(add, added).succeeded();
                check(applied_ok && bundle.filament_presets.front() == name && added.added_filaments == std::vector<std::string>{name} &&
                          filaments.find_preset(name, false)->is_visible &&
                          m_app.app_config->get(AppConfig::SECTION_FILAMENTS, name) == "true",
                      "printer_setup_adds_a_shipped_filament_to_the_list");
                const auto again = m_workspace->preview_printer_setup(add);
                check(again.valid && again.added_filaments.empty(), "printer_setup_adds_a_filament_once");

                PrinterSetupRequest back;
                back.filament_presets = std::vector<std::string>{before};
                check(m_workspace->apply_printer_setup(back, added).succeeded() && bundle.filament_presets.front() == before,
                      "printer_setup_shipped_filament_fixture_restored");
                filaments.find_preset(name, false)->is_visible = false;
                m_app.app_config->erase(AppConfig::SECTION_FILAMENTS, name);
            }
        }

        // More filaments or colours than the project has slots: the setup
        // adds slots, as the filament menu's Add another filament does, and
        // colours them after their presets.
        {
            const std::size_t        slots    = bundle.filament_presets.size();
            const std::string        last     = bundle.filament_presets.back();
            const auto*              colours  = bundle.project_config.option<ConfigOptionStrings>("filament_colour");
            const std::string        first_colour = colours->values.front();
            PrinterSetupRequest      more;
            more.filament_presets = bundle.filament_presets;
            more.filament_presets->push_back(last);
            more.filament_colours = std::vector<std::string>(slots, std::string());
            more.filament_colours->push_back("#FF0000");
            more.filament_colours->push_back("#00FF00");
            const auto preview = m_workspace->preview_printer_setup(more);
            check(preview.valid && preview.added_slots == 2 && preview.resulting.filaments.size() == slots + 2 &&
                      preview.resulting.filaments[slots].colour == "#FF0000" && preview.resulting.filaments[slots + 1].colour == "#00FF00" &&
                      preview.resulting.filaments[slots + 1].preset == last && bundle.filament_presets.size() == slots,
                  "printer_setup_preview_adds_slots_without_changing_anything");
            PrinterSetupPreview applied;
            const bool          applied_ok = m_workspace->apply_printer_setup(more, applied).succeeded();
            const auto          configured = m_workspace->configured_printer();
            check(applied_ok && bundle.filament_presets.size() == slots + 2 && bundle.filament_presets[slots] == last &&
                      bundle.filament_presets[slots + 1] == last && configured.filaments.size() == slots + 2 &&
                      configured.filaments[slots].colour == "#FF0000" && configured.filaments[slots + 1].colour == "#00FF00" &&
                      configured.filaments.front().colour == first_colour,
                  "printer_setup_adds_slots_with_their_colours");

            PrinterSetupRequest recolour;
            recolour.filament_colours = std::vector<std::string>{"#123456"};
            check(m_workspace->apply_printer_setup(recolour, applied).succeeded() &&
                      m_workspace->configured_printer().filaments.front().colour == "#123456" &&
                      bundle.filament_presets.size() == slots + 2,
                  "printer_setup_recolours_a_slot_it_keeps");

            m_plater->sidebar().delete_filament(slots + 1, 0);
            m_plater->sidebar().delete_filament(slots, 0);
            SetupCommands::set_filament_colour(*m_plater, 0, wxColour(wxString::FromUTF8(first_colour)));
            check(bundle.filament_presets.size() == slots && m_workspace->configured_printer().filaments.front().colour == first_colour,
                  "printer_setup_added_slots_fixture_restored");
        }

        // Where the print host is and its credentials: listed, never read and
        // never patched. A dummy key put into the printer being edited does
        // not come back, and neither does any other connection key.
        {
            DynamicPrintConfig&      edited = printers.get_edited_preset().config;
            const std::string        before = edited.opt_string("printhost_apikey"), dummy = "harness-host-key-not-real";
            std::vector<std::string> keys(std::begin(kWithheldSettings), std::end(kWithheldSettings));
            edited.set_key_value("printhost_apikey", new ConfigOptionString(dummy));
            keys.push_back("machine_start_gcode");
            const auto host = m_workspace->read_settings(keys, in_use);
            check(!host.error && host.items.size() == 1 && host.items[0].key == "machine_start_gcode" &&
                      host.issues.size() == std::size(kWithheldSettings) &&
                      std::all_of(host.issues.begin(), host.issues.end(), [](const SettingIssue& issue) {
                          return issue.code == "withheld_setting" && withheld_setting(issue.key);
                      }),
                  "preset_settings_host_connection_withheld");
            SettingsQuery query{"printhost_apikey"};
            query.target = in_use;
            const auto listed = m_workspace->search_settings(query);
            check(!listed.error && !listed.items.empty() && listed.items.front().key == "printhost_apikey" && !listed.items.front().writable,
                  "preset_settings_host_connection_listed_not_writable");
            const auto patched = m_workspace->preview_settings({{{"printhost_apikey", "other"}}, in_use});
            check(patched.changes.empty() && !patched.issues.empty() && patched.issues.front().code == "unsupported_setting_mutation",
                  "preset_settings_host_connection_not_patched");
            edited.set_key_value("printhost_apikey", new ConfigOptionString(before));
            check(!printers.current_is_dirty(), "preset_settings_host_connection_fixture_restored");
        }

        // The bed's size is a printer setting like any other: a search in
        // the person's words finds it, the plate takes the new size, and the
        // inverse patch puts both back.
        {
            SettingsQuery bed_query{"bed size"};
            bed_query.target = in_use;
            const auto found_bed = m_workspace->search_settings(bed_query);
            std::cerr << "BED SEARCH";
            for (const auto& item : found_bed.items) std::cerr << ' ' << item.key;
            std::cerr << (found_bed.truncated ? " (more)" : "") << std::endl;
            // On the first page, which is what the model reads; other
            // settings with "bed" in their key rank above it.
            const auto bed_item = std::find_if(found_bed.items.begin(), found_bed.items.end(),
                                               [](const SettingDefinition& item) { return item.key == "printable_area"; });
            check(!found_bed.error && bed_item != found_bed.items.end() && bed_item->writable, "preset_settings_bed_size_found_by_search");
            const bool        bed_dirty_before = printers.current_is_dirty();
            const std::string bed_before = printers.get_edited_preset().config.option("printable_area")->serialize();
            const double      width_before = m_plater->build_volume().bounding_volume2d().size().x();
            const double      side = std::abs(width_before - 250.) < 1. ? 240. : 250.;
            const std::string edge = std::to_string(int(side));
            const SettingsPatch bed{{{"printable_area", "0x0," + edge + "x0," + edge + "x" + edge + ",0x" + edge}}, in_use};
            check(m_workspace->apply_settings(bed, expected(bed), applied).succeeded() && printers.current_is_dirty(),
                  "preset_settings_bed_size_applied");
            const BoundingBoxf plate = m_plater->build_volume().bounding_volume2d();
            std::cerr << "BED SIZE asked " << side << " plate " << plate.size().x() << " x " << plate.size().y() << " was " << width_before << std::endl;
            check(std::abs(plate.size().x() - side) < 0.01 && std::abs(plate.size().y() - side) < 0.01, "preset_settings_bed_size_reaches_the_plate");
            const SettingsPatch back{{{"printable_area", bed_before}}, in_use};
            check(m_workspace->apply_settings(back, expected(back), applied).succeeded() && printers.current_is_dirty() == bed_dirty_before &&
                      std::abs(m_plater->build_volume().bounding_volume2d().size().x() - width_before) < 0.01,
                  "preset_settings_bed_size_restored");
        }

        // The gcode goes through Tab::load_config, unsaved, as a process edit does.
        const std::string gcode = "G28 ; jusprin harness";
        SettingsPatch unsaved{{{"machine_start_gcode", gcode}}, in_use};
        check(m_workspace->apply_settings(unsaved, expected(unsaved), applied).succeeded() && applied.preset_dirty &&
                  printers.current_is_dirty() && printers.get_edited_preset().config.opt_string("machine_start_gcode") == gcode,
              "preset_settings_printer_unsaved_change");
        const auto* retraction = printers.get_edited_preset().config.option<ConfigOptionFloats>("retraction_length");
        const std::string two_values = retraction->values.size() == 1 ? "0.8,0.8" : "0.8";
        check(refused({{{"retraction_length", two_values}}, in_use}, "invalid_setting_value"), "preset_settings_list_keeps_its_length");
        const SettingsPatch firmware{{{"use_firmware_retraction", "1"}, {"wipe", std::string(retraction->values.size() == 1 ? "1" : "1,1")},
                                      {"retract_before_wipe", std::string(retraction->values.size() == 1 ? "50%" : "50%,50%")}}, in_use};
        check(refused(firmware, "incompatible_settings"), "preset_settings_printer_dialog_refused");

        // Saved: in place for the person's own printer, as a copy of one Orca
        // ships, which is then the printer in use.
        const bool shipped = printers.get_selected_preset().is_system;
        SettingsPatch own{{{"machine_start_gcode", gcode + " 2"}}, in_use, printer};
        const auto own_preview = m_workspace->preview_settings(own);
        check(shipped ? !own_preview.issues.empty() && own_preview.issues.front().code == "read_only_preset" &&
                            own_preview.issues.front().suggestions == std::vector<std::string>{printer + " - Copy"} :
                        own_preview.valid,
              "preset_settings_save_in_place_only_for_a_user_preset");
        const std::string saved_name = shipped ? printer + " - Copy" : printer;
        SettingsPatch save{{{"machine_start_gcode", gcode + " 2"}}, in_use, saved_name};
        check(m_workspace->apply_settings(save, expected(save), applied).succeeded() && applied.saved_as == saved_name && !applied.preset_dirty,
              "preset_settings_printer_saved");
        const Preset* copy = printers.find_preset(saved_name, false);
        check(copy != nullptr && !copy->is_system && printers.get_selected_preset_name() == saved_name &&
                  copy->config.opt_string("machine_start_gcode") == gcode + " 2" && !printers.current_is_dirty(),
              "preset_settings_printer_saved_is_selected");
        if (shipped)
            check(printers.find_preset(printer, false)->config.opt_string("machine_start_gcode") != gcode + " 2",
                  "preset_settings_shipped_printer_unchanged");
        check(m_workspace->snapshot().setup.printer_preset == saved_name, "workspace_names_the_printer_by_preset_name");

        // A saved printer the project does not use is written in place, and
        // stays unselected.
        if (shipped) {
            check(m_app.get_tab(Preset::TYPE_PRINTER)->select_preset(printer) && printers.get_selected_preset_name() == printer,
                  "preset_settings_printer_reselected");
            const SettingsTarget other{SettingsScope::Printer, {}, saved_name};
            check(refused({{{"machine_start_gcode", "G28 ; other"}}, other}, "not_selected"), "preset_settings_unselected_needs_persist");
            SettingsPatch in_place{{{"machine_start_gcode", "G28 ; other"}}, other, saved_name};
            check(m_workspace->apply_settings(in_place, expected(in_place), applied).succeeded() && applied.saved_as == saved_name,
                  "preset_settings_unselected_printer_saved");
            check(printers.get_selected_preset_name() == printer &&
                      printers.find_preset(saved_name, false)->config.opt_string("machine_start_gcode") == "G28 ; other",
                  "preset_settings_unselected_printer_written_not_selected");
        }

        // A filament in the project: opened in its slot as the sidebar's edit
        // button opens it, then saved; a copy of one Orca ships takes its slot.
        const std::string filament = bundle.filament_presets.front();
        const SettingsTarget slot{SettingsScope::Filament, {}, filament};
        // One temperature per nozzle kind the filament knows: a list keeps
        // its length (Bambu's X1C filaments hold two).
        const auto* temperatures = filaments.find_preset(filament, false)->config.option<ConfigOptionInts>("nozzle_temperature");
        std::string hotter;
        for (const int temperature : temperatures->values)
            hotter += (hotter.empty() ? "" : ",") + std::to_string(temperature + 5);
        const bool        shipped_filament = filaments.find_preset(filament, false)->is_system;
        const std::string filament_name    = shipped_filament ? filament + " - Copy" : filament;
        check(refused({{{"filament_max_volumetric_speed", "0.2"}}, slot, filament_name}, "invalid_setting_value"),
              "preset_settings_filament_dialog_refused");
        SettingsPatch     warmer{{{"nozzle_temperature", hotter}, {"nozzle_temperature_initial_layer", hotter}}, slot, filament_name};
        const auto warmer_preview = m_workspace->preview_settings(warmer);
        check(warmer_preview.valid, "preset_settings_filament_preview_valid");
        check(m_workspace->apply_settings(warmer, previewed_changes(warmer_preview), applied).succeeded() &&
                  applied.saved_as == filament_name,
              "preset_settings_filament_saved");
        check(bundle.filament_presets.front() == filament_name &&
                  filaments.find_preset(filament_name, false)->config.opt_serialize("nozzle_temperature") == hotter &&
                  !filaments.current_is_dirty(),
              "preset_settings_filament_in_its_slot");

        // Tab::save_preset asks before saving a first-layer temperature far
        // from the other layers'. Preview forwards it as OrcaSlicer asks it,
        // with the values it accepts, and the save goes ahead unasked.
        Tab*        filament_tab = m_app.get_tab(Preset::TYPE_FILAMENT);
        const std::vector<int> saved_temperatures = filaments.find_preset(filament_name, false)->config.option<ConfigOptionInts>("nozzle_temperature")->values;
        const auto  plus = [](const std::vector<int>& values, int by) {
            std::string text;
            for (const int value : values) text += (text.empty() ? "" : ",") + std::to_string(value + by);
            return text;
        };
        const std::string far_text = plus(saved_temperatures, 40);
        const SettingsPatch far_save{{{"nozzle_temperature_initial_layer", far_text}}, {SettingsScope::Filament, {}, filament_name}, filament_name};
        const auto          far_preview = m_workspace->preview_settings(far_save);
        const auto          question    = std::find_if(far_preview.warnings.begin(), far_preview.warnings.end(),
                                                       [](const SettingIssue& issue) { return issue.code == kSkippedConfirmation; });
        check(far_preview.valid && question != far_preview.warnings.end() && question->key == "nozzle_temperature_initial_layer" &&
                  question->min == saved_temperatures.front() - 30 && question->max == saved_temperatures.front() + 30,
              "skipped_save_confirmation_forwarded_with_the_values_orca_accepts");
        std::vector<std::string> asked;
        {
            ScopedDialogListener listener([&asked](wxWindow&, const DialogFacts& facts) -> std::optional<int> { asked.push_back(squashed(facts.text)); return wxID_NO; });
            DynamicPrintConfig by_hand = filaments.get_edited_preset().config;
            by_hand.set_deserialize_strict("nozzle_temperature_initial_layer", far_text);
            filament_tab->load_config(by_hand);
            filament_tab->validate_filament_temperature_pairs();
            filaments.discard_current_changes();
            filament_tab->load_current_preset();
        }
        // The dialog's words are the question, then its "don't warn again" box.
        const auto forwarded = skipped_confirmations_of(far_preview);
        std::cerr << "CONFIRMATION save Orca asks: " << listed(asked) << '\n';
        check(forwarded.size() == 1 && asked.size() == 1 && asked[0].rfind(forwarded[0], 0) == 0, "skipped_save_confirmation_is_what_orca_asks");
        const auto saved_first_layer = [&] { return filaments.find_preset(filament_name, false)->config.opt_serialize("nozzle_temperature_initial_layer"); };
        check(m_workspace->apply_settings(far_save, previewed_changes(far_preview), applied).succeeded() && saved_first_layer() == far_text,
              "skipped_save_confirmation_applies_as_sent_unasked");

        // Saving another of the project's filaments opens it in the tab, which
        // drops the unsaved edits of the one open there; preview lists them.
        filaments.get_edited_preset().config.set_deserialize_strict("nozzle_temperature_initial_layer", hotter);
        m_plater->sidebar().add_filament();
        const auto other = std::find_if(filaments.begin(), filaments.end(), [&](const Preset& preset) {
            return preset.is_visible && preset.is_compatible && preset.name != filament_name;
        });
        bundle.set_filament_preset(1, other->name);
        const SettingsPatch elsewhere{{{"nozzle_temperature", plus(other->config.option<ConfigOptionInts>("nozzle_temperature")->values, 5)}},
                                      {SettingsScope::Filament, {}, other->name}, other->name + " - Harness"};
        const auto elsewhere_preview = m_workspace->preview_settings(elsewhere);
        check(elsewhere_preview.valid && std::any_of(elsewhere_preview.warnings.begin(), elsewhere_preview.warnings.end(), [](const SettingIssue& issue) {
                  return issue.code == "discards_unsaved_edits" && issue.allowed == std::vector<std::string>{"nozzle_temperature_initial_layer"};
              }), "drop_edits_preview_lists_them");
        check(m_workspace->apply_settings(elsewhere, previewed_changes(elsewhere_preview), applied).succeeded() &&
                  bundle.filament_presets[1] == elsewhere.persist_as && !filaments.current_is_dirty() && saved_first_layer() == far_text,
              "drop_edits_saves_the_other_filament_unasked");
        m_plater->sidebar().delete_filament(1, 0);
        check(filament_tab->select_preset(filament_name) && bundle.filament_presets.size() == 1, "drop_edits_fixture_restored");
        check(dialogs.count == 0, "preset_settings_no_modal_dialog_reached");
    }

    // A different value of a setting's own type: the other state of a switch,
    // the next choice of a list, a number one step away inside its bounds,
    // one more comment line of g-code. Nothing for the types and free-form
    // strings a generic step cannot change meaningfully.
    static std::optional<std::string> another_value(const SettingDefinition& def, const std::string& current)
    {
        const bool        list = def.type.size() > 2 && def.type.compare(def.type.size() - 2, 2, "[]") == 0;
        const std::string type = list ? def.type.substr(0, def.type.size() - 2) : def.type;
        if (type == "string") {
            if (!list && (def.key.find("gcode") != std::string::npos || def.key.find("notes") != std::string::npos))
                return current + "\n; sweep";
            if (!list) return current.empty() ? std::string("sweep") : current + " sweep";
            // A list of texts keeps its length: each one gains a word.
            if (current.empty()) return std::string("\"sweep\"");
            std::string result;
            for (std::size_t start = 0; start <= current.size();) {
                const std::size_t end = std::min(current.find(';', start), current.size());
                std::string       one = current.substr(start, end - start);
                if (one.size() >= 2 && one.front() == '"' && one.back() == '"') one = one.substr(1, one.size() - 2);
                result += std::string(start == 0 ? "" : ";") + "\"" + one + " sweep\"";
                start = end + 1;
            }
            return result;
        }
        if (type == "point") {
            // Each point moves by a millimetre; an empty list gets one square.
            if (current.empty()) return list ? std::optional<std::string>("0x0,10x0,10x10,0x10") : std::nullopt;
            std::string result;
            for (std::size_t start = 0; start <= current.size();) {
                const std::size_t end = std::min(current.find(',', start), current.size());
                const std::string one = current.substr(start, end - start);
                const std::size_t by  = one.find('x');
                if (by == std::string::npos) return std::nullopt;
                std::ostringstream moved;
                moved.imbue(std::locale::classic());
                moved.precision(12);
                moved << std::stod(one.substr(0, by)) + 1 << 'x' << std::stod(one.substr(by + 1)) + 1;
                result += (start == 0 ? "" : ",") + moved.str();
                start = end + 1;
            }
            return result;
        }
        const auto step = [&](const std::string& value) -> std::optional<std::string> {
            if (value == "nil") return value;
            if (type == "boolean") return std::string(value == "1" ? "0" : "1");
            if (type == "enum") {
                const auto found = std::find(def.enum_values.begin(), def.enum_values.end(), value);
                if (def.enum_values.size() < 2 || found == def.enum_values.end()) return std::nullopt;
                return found + 1 == def.enum_values.end() ? def.enum_values.front() : *(found + 1);
            }
            const bool percent = !value.empty() && value.back() == '%';
            if (type != "integer" && type != "float" && type != "percent" && type != "float_or_percent") return std::nullopt;
            double number;
            std::istringstream input(percent ? value.substr(0, value.size() - 1) : value);
            input.imbue(std::locale::classic());
            if (!(input >> number)) return std::nullopt;
            // Orca prints six significant digits: a hundredth of a large
            // number would read back unchanged.
            const double delta = (type == "float" || (type == "float_or_percent" && !percent)) && std::abs(number) < 100 ? 0.01 : 1;
            double       next  = number + delta;
            if (def.max && next > *def.max) next = number - delta;
            if (def.min && next < *def.min) return std::nullopt;
            std::ostringstream output;
            output.imbue(std::locale::classic());
            output.precision(12);
            output << next << (percent ? "%" : "");
            return output.str();
        };
        if (!list) return step(current);
        std::string result;
        for (std::size_t start = 0; start <= current.size();) {
            const std::size_t end = std::min(current.find(',', start), current.size());
            const auto        next = step(current.substr(start, end - start));
            if (!next) return std::nullopt;
            result += (start == 0 ? "" : ",") + *next;
            start = end + 1;
        }
        return result;
    }

    // Every setting a scope holds, one at a time, through the same preview and
    // apply a tool call makes: a blocked one is refused, and any other either
    // is refused by a guard with a reason or applies with no dialog, reads
    // back as reported, and is put back by the inverse patch. What the write
    // blacklist leaves open is proven here, not key by key in a document.
    // Words with every run of spaces and line breaks as one space: a dialog
    // lays its message out again.
    static std::string squashed(const std::string& text)
    {
        std::string result;
        bool        gap = false;
        for (const unsigned char c : text) {
            if (std::isspace(c)) {
                gap = !result.empty();
                continue;
            }
            if (gap) result += ' ';
            gap = false;
            result += static_cast<char>(c);
        }
        return result;
    }

    // The questions a preview forwards (SkippedConfirmations.hpp).
    static std::vector<std::string> skipped_confirmations_of(const SettingsPreview& preview)
    {
        std::vector<std::string> words;
        for (const auto& warning : preview.warnings)
            if (warning.code == kSkippedConfirmation) words.push_back(squashed(warning.message));
        std::sort(words.begin(), words.end());
        return words;
    }

    // The same changes made by hand: each value is put in the tab's config as
    // a field puts it, then OrcaSlicer's own handler runs for it. Every dialog
    // the handler opens is written down and answered Yes, so that a question
    // asked only after another is reached too. The caller restores the config.
    std::vector<std::string> asked_by_hand(Tab& tab, SettingsScope scope, const std::vector<SettingChange>& changes, std::string& fault)
    {
        std::vector<std::string> words;
        ScopedDialogListener     listener([&words](wxWindow&, const DialogFacts& facts) -> std::optional<int> {
            words.push_back(squashed(facts.text));
            return facts.yes ? wxID_YES : wxID_OK;
        });
        DynamicPrintConfig& config = *tab.get_config();
        for (const auto& change : changes) config.set_deserialize_strict(change.key, change.after);
        for (const auto& change : changes) {
            // The value a field of this type hands the handler.
            const ConfigOption* option = config.option(change.key);
            boost::any          value;
            switch (option->type()) {
            case coBool: value = config.opt_bool(change.key); break;
            case coInt: value = config.opt_int(change.key); break;
            case coEnum: value = option->getInt(); break;
            case coFloat: value = config.opt_float(change.key); break;
            case coString: value = config.opt_string(change.key); break;
            case coBools:
                if (const auto& flags = static_cast<const ConfigOptionVector<unsigned char>*>(option)->values; !flags.empty())
                    value = flags.front();
                break;
            case coFloats:
            case coPercents: // a percent field hands over the number, as a float field does
                if (const auto& numbers = static_cast<const ConfigOptionVector<double>*>(option)->values; !numbers.empty())
                    value = numbers.front();
                break;
            default: break;
            }
            // The printer tab names a per-extruder field with its index.
            const bool indexed = scope == SettingsScope::Printer && option->is_vector();
            try {
                tab.on_value_change(indexed ? change.key + "#0" : change.key, value);
            } catch (const std::exception& error) {
                fault = "Orca's handler threw on " + change.key + ": " + error.what();
            }
        }
        std::sort(words.begin(), words.end());
        return words;
    }

    static std::string listed(const std::vector<std::string>& items)
    {
        std::string text;
        for (const auto& item : items) text += (text.empty() ? "" : " | ") + item;
        return text.empty() ? "nothing" : text;
    }

    // OrcaSlicer asks a person about some changes (Tab::on_value_change). A
    // patch is not asked: preview forwards the question, and it has to be the
    // one OrcaSlicer asks, when it asks it. Each case is a state, a patch, and
    // how many questions that patch raises.
    void verify_skipped_confirmations()
    {
        struct DialogProbe : UnansweredDialogObserver {
            int count{0};
            int Enter(wxDialog*) override { ++count; return wxID_CANCEL; }
        } dialogs;
        dialogs.Register();
        PresetBundle& bundle       = *m_app.preset_bundle;
        Tab*          process_tab  = m_app.get_tab(Preset::TYPE_PRINT);
        Tab*          filament_tab = m_app.get_tab(Preset::TYPE_FILAMENT);
        Tab*          printer_tab  = m_app.get_tab(Preset::TYPE_PRINTER);
        DynamicPrintConfig&      process  = bundle.prints.get_edited_preset().config;
        DynamicPrintConfig&      filament = bundle.filaments.get_edited_preset().config;
        DynamicPrintConfig&      printer  = bundle.printers.get_edited_preset().config;
        const DynamicPrintConfig original_process = process, original_filament = filament, original_printer = printer;
        const SettingsTarget     filament_target{SettingsScope::Filament, {}, bundle.filaments.get_selected_preset_name()};
        const SettingsTarget     printer_target{SettingsScope::Printer, {}, bundle.printers.get_selected_preset_name()};
        using Values = std::map<std::string, std::string>;

        // A switch held once per extruder, with every extruder set alike.
        const auto every = [](const DynamicPrintConfig& config, const std::string& key, const char* value) {
            std::string text;
            for (std::size_t index = 0; index < static_cast<const ConfigOptionVectorBase*>(config.option(key))->size(); ++index)
                text += (index ? "," : "") + std::string(value);
            return text;
        };

        std::vector<SettingIssue> seen; // the questions of the case just run
        const auto run = [&](const std::string& name, const SettingsTarget& target, const Values& given, const Values& changes,
                             std::size_t expected) {
            Tab* tab = target.scope == SettingsScope::Filament ? filament_tab : target.scope == SettingsScope::Printer ? printer_tab : process_tab;
            DynamicPrintConfig&       config   = *tab->get_config();
            const DynamicPrintConfig& original = target.scope == SettingsScope::Filament ? original_filament :
                                                 target.scope == SettingsScope::Printer  ? original_printer : original_process;
            DynamicPrintConfig state = config;
            for (const auto& [key, value] : given) state.set_deserialize_strict(key, value);
            tab->load_config(state);
            const DynamicPrintConfig arranged = config;

            const SettingsPatch patch{changes, target};
            const auto          preview = m_workspace->preview_settings(patch);
            seen.clear();
            for (const auto& warning : preview.warnings)
                if (warning.code == kSkippedConfirmation) seen.push_back(warning);
            for (const auto& issue : preview.issues) std::cerr << "CONFIRMATION " << name << " issue: " << issue.key << ' ' << issue.code << ' ' << issue.message << '\n';
            check(preview.valid, "skipped_confirmation_" + name + "_patch_is_valid");
            check(seen.size() == expected, "skipped_confirmation_" + name + "_forwards_" + std::to_string(expected));
            if (!preview.valid) {
                tab->load_config(original);
                return;
            }

            std::string fault;
            const auto  asked = asked_by_hand(*tab, target.scope, preview.changes, fault);
            std::cerr << "CONFIRMATION " << name << " Orca asks: " << listed(asked) << '\n';
            if (asked != skipped_confirmations_of(preview)) std::cerr << "CONFIRMATION " << name << " forwarded: " << listed(skipped_confirmations_of(preview)) << '\n';
            if (!fault.empty()) std::cerr << "CONFIRMATION " << name << " fault: " << fault << '\n';
            check(fault.empty() && asked == skipped_confirmations_of(preview), "skipped_confirmation_" + name + "_is_what_orca_asks");
            tab->load_config(arranged);

            // The patch itself applies as sent, and nobody is asked.
            const int       before = dialogs.count;
            SettingsPreview applied;
            const bool      ok = m_workspace->apply_settings(patch, previewed_changes(preview), applied).succeeded();
            bool            as_sent = ok;
            for (const auto& [key, value] : changes) {
                DynamicPrintConfig sent = config;
                sent.set_deserialize_strict(key, value);
                as_sent = as_sent && config.option(key)->serialize() == sent.option(key)->serialize();
            }
            check(as_sent && dialogs.count == before, "skipped_confirmation_" + name + "_applies_as_sent_unasked");
            tab->load_config(original);
        };
        const SettingsTarget print{};

        // The prime tower and what needs it.
        run("tower_off_under_smooth_timelapse", print, {{"timelapse_type", "1"}, {"enable_prime_tower", "1"}}, {{"enable_prime_tower", "0"}}, 1);
        run("tower_on_with_precise_z", print, {{"enable_prime_tower", "0"}, {"precise_z_height", "1"}}, {{"enable_prime_tower", "1"}}, 1);
        // OrcaSlicer turns clumping detection back off on a printer without
        // it, as this one is: a change that does not take raises nothing.
        const auto no_change = m_workspace->preview_settings({{{"enable_wrapping_detection", "1"}}});
        check(no_change.valid && no_change.changes.empty() && skipped_confirmations_of(no_change).empty(),
              "skipped_confirmation_a_change_that_does_not_take_forwards_0");
        // A printer that has it.
        printer.set_deserialize_strict("printer_model", "Bambu Lab P2S");
        run("tower_off_under_timelapse_and_clumping", print,
            {{"timelapse_type", "1"}, {"enable_prime_tower", "1"}, {"enable_wrapping_detection", "1"}}, {{"enable_prime_tower", "0"}}, 2);
        run("tower_off_under_clumping_alone", print, {{"enable_prime_tower", "1"}, {"enable_wrapping_detection", "1"}},
            {{"enable_prime_tower", "0"}}, 1); // asked without smooth timelapse since 2.5.0
        run("clumping_on_without_tower", print, {{"enable_prime_tower", "0"}}, {{"enable_wrapping_detection", "1"}}, 1);
        printer = original_printer;
        run("precise_z_on_with_tower", print, {{"enable_prime_tower", "1"}}, {{"precise_z_height", "1"}}, 1);
        run("smooth_timelapse_without_tower", print, {{"enable_prime_tower", "0"}}, {{"timelapse_type", "1"}}, 1);
        check(seen.size() == 1 && seen.front().key == "timelapse_type" && seen.front().suggestions == std::vector<std::string>{"enable_prime_tower=1"},
              "skipped_confirmation_smooth_timelapse_names_what_yes_sets");
        run("smooth_timelapse_with_the_tower", print, {{"enable_prime_tower", "0"}}, {{"timelapse_type", "1"}, {"enable_prime_tower", "1"}}, 0);

        // Printing by object, on a printer whose bed moves.
        run("by_object_on_this_printer", print, {}, {{"print_sequence", "by object"}}, 0);
        printer.set_deserialize_strict("printer_structure", "i3");
        run("by_object_on_a_bed_slinger", print, {}, {{"print_sequence", "by object"}}, 1);
        printer = original_printer;

        run("overhangs_made_printable", print, {}, {{"make_overhang_printable", "1"}}, 1);
        run("overhangs_left_alone", print, {{"make_overhang_printable", "1"}}, {{"make_overhang_printable", "0"}}, 0);

        // A rotation template, on a pattern that rotates itself.
        run("rotate_template_on_gyroid", print, {{"sparse_infill_pattern", "gyroid"}}, {{"sparse_infill_rotate_template", "0,90"}}, 1);
        run("rotate_template_on_rectilinear", print, {{"sparse_infill_pattern", "rectilinear"}}, {{"sparse_infill_rotate_template", "0,90"}}, 0);
        run("rotate_template_edited", print, {{"sparse_infill_pattern", "gyroid"}, {"sparse_infill_rotate_template", "0,90"}},
            {{"sparse_infill_rotate_template", "0,45"}}, 0);

        // Support printed in a support material that does not dissolve.
        run("support_in_an_ordinary_filament", print, {}, {{"support_filament", "1"}}, 0);
        filament.set_deserialize_strict("filament_is_support", every(filament, "filament_is_support", "1"));
        run("support_base_in_support_material", print, {}, {{"support_filament", "1"}}, 1);
        run("support_interface_in_support_material", print, {}, {{"support_interface_filament", "1"}}, 1);
        Values with_the_rest{{"support_interface_filament", "1"}};
        for (const auto& pair : seen.empty() ? std::vector<std::string>{} : seen.front().suggestions)
            with_the_rest[pair.substr(0, pair.find('='))] = pair.substr(pair.find('=') + 1);
        std::cerr << "CONFIRMATION support interface, Yes sets: " << listed(seen.empty() ? std::vector<std::string>{} : seen.front().suggestions) << '\n';
        check(with_the_rest.size() == 5 && with_the_rest.count("support_top_z_distance") && with_the_rest.count("support_interface_spacing") &&
                  with_the_rest.count("support_interface_pattern") && with_the_rest.count("independent_support_layer_height"),
              "skipped_confirmation_support_interface_names_what_yes_sets");
        run("support_interface_with_what_yes_sets", print, {}, with_the_rest, 0);
        filament = original_filament;

        // A layer height the nozzle's limits do not cover.
        run("layer_height_below_the_nozzle_minimum", print, {}, {{"layer_height", "0.04"}}, 1);
        check(seen.size() == 1 && seen.front().min && seen.front().max &&
                  *seen.front().min == printer.opt_float("min_layer_height", 0) && *seen.front().max == printer.opt_float("max_layer_height", 0),
              "skipped_confirmation_layer_height_gives_the_limits");
        printer.set_deserialize_strict("max_layer_height", every(printer, "max_layer_height", "0.14"));
        run("layer_height_above_a_fine_nozzle_maximum", print, {}, {{"layer_height", "0.16"}}, 1);
        printer = original_printer;

        // An override on one object is asked about as the process is.
        const SettingsTarget object{SettingsScope::Object, m_workspace->snapshot().plates.front().objects.front().id, {}};
        const auto           overridden = m_workspace->preview_settings({{{"make_overhang_printable", "1"}}, object});
        check(overridden.valid && skipped_confirmations_of(overridden).size() == 1, "skipped_confirmation_object_override_forwards_1");

        // The long retraction switches, of the printer and of a filament.
        run("printer_long_retraction_on", printer_target, {{"long_retractions_when_cut", every(printer, "long_retractions_when_cut", "0")}},
            {{"long_retractions_when_cut", every(printer, "long_retractions_when_cut", "1")}}, 1);
        run("printer_long_retraction_off", printer_target, {{"long_retractions_when_cut", every(printer, "long_retractions_when_cut", "1")}},
            {{"long_retractions_when_cut", every(printer, "long_retractions_when_cut", "0")}}, 0);
        run("filament_long_retraction_on", filament_target,
            {{"filament_long_retractions_when_cut", every(filament, "filament_long_retractions_when_cut", "0")}},
            {{"filament_long_retractions_when_cut", every(filament, "filament_long_retractions_when_cut", "1")}}, 1);

        check(process.diff(original_process).empty() && filament.diff(original_filament).empty() && printer.diff(original_printer).empty(),
              "skipped_confirmations_leave_the_presets_as_they_were");
        check(dialogs.count == 0, "skipped_confirmations_no_modal_dialog_reached");
    }

    void verify_every_writable_setting()
    {
        struct DialogProbe : UnansweredDialogObserver {
            int count{0};
            int Enter(wxDialog*) override { ++count; return wxID_CANCEL; }
        } dialogs;
        dialogs.Register();
        PresetBundle& bundle = *m_app.preset_bundle;
        for (const SettingsScope scope : {SettingsScope::Process, SettingsScope::Filament, SettingsScope::Printer}) {
            PresetCollection& collection = scope == SettingsScope::Filament ? static_cast<PresetCollection&>(bundle.filaments) :
                                           scope == SettingsScope::Printer  ? static_cast<PresetCollection&>(bundle.printers) :
                                                                              static_cast<PresetCollection&>(bundle.prints);
            Tab* tab = m_app.get_tab(collection.type());
            SettingsTarget target{scope, {}, scope == SettingsScope::Process ? std::string() : collection.get_selected_preset_name()};
            const DynamicPrintConfig& config   = collection.get_edited_preset().config;
            const DynamicPrintConfig  original = config;
            const bool                dirty    = collection.current_is_dirty();
            std::size_t defined = 0, blocked = 0, applied_count = 0;
            std::vector<std::string> unswept, unchanged, refused, rewrote, inexact, questioned, failed, locked_out;
            // A settings change selects nothing: the print, the filaments and
            // the printer in use are the ones in use afterwards.
            const auto in_use_now = [&bundle] {
                std::string names = bundle.printers.get_selected_preset_name() + "|" + bundle.prints.get_selected_preset_name();
                for (const std::string& filament : bundle.filament_presets) names += "|" + filament;
                return names;
            };
            const std::string in_use_before = in_use_now();
            for (const SettingDefinition& def : scope_definitions(scope)) {
                ++defined;
                const std::string& key  = def.key;
                const auto         read = m_workspace->read_settings({key}, target);
                if (withheld_setting(key)) {
                    // Neither read nor written: its value never leaves the app.
                    if (!read.items.empty() || read.issues.size() != 1 || read.issues.front().code != "withheld_setting" || def.writable)
                        failed.push_back(key + " (withheld, but read or writable)");
                    ++blocked;
                    continue;
                }
                if (read.items.size() != 1) { failed.push_back(key + " (not readable)"); continue; }
                const std::string current = read.items.front().value;
                if (!def.writable) {
                    const auto issues = m_workspace->preview_settings({{{key, current}}, target}).issues;
                    if (issues.empty() || issues.front().code != "unsupported_setting_mutation") failed.push_back(key + " (blocked, not refused)");
                    ++blocked;
                    continue;
                }
                const auto candidate = another_value(def, current);
                if (!candidate) { unswept.push_back(key); continue; }
                const SettingsPatch patch{{{key, *candidate}}, target};
                const auto preview = m_workspace->preview_settings(patch);
                if (!preview.valid) {
                    refused.push_back(key + "=" + *candidate + " (" + (preview.issues.empty() ? "?" : preview.issues.front().code + " on " + preview.issues.front().key) + ")");
                    continue;
                }
                if (preview.changes.empty()) { unchanged.push_back(key + "=" + *candidate); continue; }
                std::cerr << "SWEEP " << scope_name(scope) << ' ' << key << '=' << preview.changes.front().after << std::endl;
                const int       before_dialogs = dialogs.count;
                SettingsPreview applied;
                const auto result = m_workspace->apply_settings(patch, previewed_changes(preview), applied);
                std::string fault;
                if (!result.succeeded()) fault = "apply failed: " + result.message;
                else if (dialogs.count != before_dialogs) fault = "opened a dialog";
                else if (config.option(key)->serialize() != applied.changes.front().after) fault = "value is not the one reported";
                else if (!collection.current_is_dirty()) fault = "preset not marked changed";
                if (in_use_now() != in_use_before)
                    fault += std::string(fault.empty() ? "" : "; ") + "the presets in use changed from " + in_use_before + " to " + in_use_now();
                if (result.succeeded() && !applied.dependencies.empty()) {
                    std::string others;
                    for (const auto& change : applied.dependencies) others += (others.empty() ? "" : ",") + change.key;
                    rewrote.push_back(key + " -> " + others);
                }
                if (result.succeeded()) {
                    ++applied_count;
                    SettingsPatch inverse{{}, target};
                    for (const auto& change : previewed_changes(applied)) inverse.changes[change.key] = change.before;
                    const auto back = m_workspace->preview_settings(inverse);
                    // A value Orca holds more exactly than it prints (a default
                    // written as 0.01f) comes back as its printed value: the
                    // same text, a preset still marked changed, as when a
                    // person retypes it.
                    const auto same_text = [&] {
                        const auto keys = config.diff(original);
                        return std::all_of(keys.begin(), keys.end(), [&](const std::string& other) {
                            return config.option(other)->serialize() == original.option(other)->serialize();
                        });
                    };
                    if (!back.valid && !back.issues.empty() && back.issues.front().code == "workspace_unavailable") {
                        // The change left no FFF printer selected, so no tool
                        // can take it back: the person does, in the app.
                        locked_out.push_back(key);
                    } else if (!back.valid || !m_workspace->apply_settings(inverse, previewed_changes(back), applied).succeeded() || !same_text()) {
                        std::string why = !back.valid ? "refused: " + (back.issues.empty() ? std::string("?") : back.issues.front().code + " " + back.issues.front().message) : "left changed:";
                        if (back.valid)
                            for (const std::string& other : config.diff(original)) why += " " + other;
                        fault += std::string(fault.empty() ? "" : "; ") + "inverse patch did not restore it (" + why + ")";
                    }
                    else if (!config.diff(original).empty())
                        inexact.push_back(key);
                    else if (collection.current_is_dirty() != dirty)
                        fault += std::string(fault.empty() ? "" : "; ") + "preset still marked changed after the inverse patch";
                }
                // The same change by hand: what OrcaSlicer asks then is
                // what preview forwarded, and nothing else. A question
                // upstream adds, drops or rewords fails here.
                if (result.succeeded()) {
                    if (!config.diff(original).empty()) tab->load_config(original);
                    std::string threw;
                    const auto  asked = asked_by_hand(*tab, scope, preview.changes, threw);
                    if (!asked.empty()) questioned.push_back(key);
                    if (!threw.empty() || asked != skipped_confirmations_of(preview))
                        fault += std::string(fault.empty() ? "" : "; ") + (threw.empty() ? "" : threw + "; ") + "Orca asks " + listed(asked) +
                                 ", preview forwarded " + listed(skipped_confirmations_of(preview));
                }
                if (!fault.empty()) failed.push_back(key + " (" + fault + ")");
                if (!config.diff(original).empty()) tab->load_config(original);
            }
            const auto list = [](const std::vector<std::string>& items) {
                std::string text;
                for (const auto& item : items) text += (text.empty() ? "" : "; ") + item;
                return text;
            };
            const std::string name = scope_name(scope);
            std::cerr << "SWEEP SUMMARY " << name << ": " << defined << " settings, " << blocked << " blocked, " << applied_count
                      << " applied and restored, " << refused.size() << " refused by a guard, " << unchanged.size()
                      << " left as they were by Orca, " << unswept.size() << " with no generic other value, " << failed.size() << " failed\n";
            std::cerr << "SWEEP REFUSED " << name << ": " << list(refused) << '\n';
            std::cerr << "SWEEP REWROTE " << name << ": " << list(rewrote) << '\n';
            std::cerr << "SWEEP UNCHANGED " << name << ": " << list(unchanged) << '\n';
            std::cerr << "SWEEP ASKED BY ORCA " << name << ": " << list(questioned) << '\n';
            std::cerr << "SWEEP RESTORED AS PRINTED " << name << ": " << list(inexact) << '\n';
            std::cerr << "SWEEP NOT SWEPT " << name << ": " << list(unswept) << '\n';
            std::cerr << "SWEEP LOCKED OUT " << name << ": " << list(locked_out) << '\n';
            std::cerr << "SWEEP FAILED " << name << ": " << list(failed) << '\n';
            // A printer set to a technology other than FFF is one the tools
            // no longer work on. Kenneth kept the setting writable knowing
            // this (2026-11-21: "Leave it unblocked"); any other setting that
            // does the same is a failure.
            check(locked_out == (scope == SettingsScope::Printer ? std::vector<std::string>{"printer_technology"} : std::vector<std::string>{}),
                  "settings_sweep_" + name + "_only_printer_technology_locks_the_tools_out");
            check(failed.empty(), "settings_sweep_" + name + "_every_setting_applies_and_restores");
            check(applied_count > defined / 2, "settings_sweep_" + name + "_covers_most_settings");
            check(config.diff(original).empty(), "settings_sweep_" + name + "_leaves_the_preset_as_it_was");
        }
        check(dialogs.count == 0, "settings_sweep_no_modal_dialog_reached");
    }

    static bool current_values_equal(const DynamicPrintConfig& a, const DynamicPrintConfig& b) { return a.diff(b).empty(); }

    void check(bool condition, const std::string& name)
    {
        std::cerr << "HARNESS CHECK " << name << ' ' << (condition ? "PASS" : "FAIL") << '\n';
        if (!condition)
            ++m_failures;
    }

    void setup_and_run_commands()
    {
        Plater* plater = m_app.plater();
        check(plater != nullptr, "plater_ready");
        if (plater == nullptr) {
            fail("Plater was not constructed");
            return;
        }
        m_plater = plater;

        verify_projects_folder_before_first_save();
        verify_selection_tail_redo();
        // The canvas initializes GL while loading the first model. Selection
        // is built from its volumes, so without usable GL (on Windows: no Mesa
        // opengl32.dll beside the harness) the later checks fail without
        // naming the cause, and the gizmo check crashes. Stop here instead.
        if (!m_plater->canvas3D()->is_initialized()) {
            fail("the 3D canvas did not initialize OpenGL; on Windows without a GPU, run "
                 "src/slic3r/GUI/JusPrin/Testing/windows-gl/provision-mesa-windows.ps1 on this build tree");
            return;
        }
        verify_cross_plate_duplicate();
        verify_plate_membership_after_cut();
        verify_split_of_one_part_with_a_modifier();
        verify_add_shapes();
        verify_local_versions();
        verify_reopened_local_versions();
        verify_paint_version_resources();
        verify_pause_layer_version();
        verify_attachment_retention();
        verify_legacy_delete_history();
        verify_disabled_gizmo_wheel();
        verify_plate_type();
        verify_printer_with_one_plate();
        verify_layout_checks_before_changing();
        verify_layout_enabled_in_details();
        verify_first_model_is_not_an_edit();
        verify_released_preset_values_are_not_edits();
        verify_project_replaced_after_its_folder();
        verify_printer_switch_keeps_project_filaments();

        check(m_plater->new_project(true, true) != wxID_CANCEL, "new_project_fixture");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        const std::vector<size_t> loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{cube}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(loaded.size() == 1, "repository_cube_loaded");
        const int second_index = m_plater->duplicate_object(0);
        check(second_index == 1, "second_fixture_object_created");
        PartPlateList& plates = m_plater->get_partplate_list();
        const int second_plate = plates.create_plate(true);
        check(second_plate == 1, "second_fixture_plate_created");
        check(plates.add_to_plate(1, 0, second_plate) == 0, "fixture_object_moved_to_second_plate");
        // The loader does not place the first object on a plate; center it so
        // the fixture is deterministically on-bed with one object per plate.
        check(plates.get_plate(0)->add_instance(0, 0, true) == 0, "fixture_object_centered_on_first_plate");
        m_plater->canvas3D()->reload_scene(true, true);
        check(m_plater->canvas3D()->get_volumes_count() >= 2, "fixture_render_volumes_loaded");

        m_workspace = std::make_unique<OrcaWorkspaceAdapter>(*m_plater);
        m_subscription = m_workspace->subscribe([this](const WorkspaceChanged& change) {
            m_changes.emplace_back(change);
            const WorkspaceSnapshot observed = m_workspace->snapshot();
            check(observed.revision == change.revision, "event_snapshot_revision_agrees");
            check(observed.session == change.session, "event_snapshot_session_agrees");
        });
        m_edit_subscription = m_workspace->subscribe_edits([this](const WorkspaceEdit& edit) { m_edits.push_back(edit); });

        const WorkspaceSnapshot initial = m_workspace->snapshot();
        verify_process_settings();
        // The change log reads settings from the presets' own differences.
        check(std::any_of(m_edits.begin(), m_edits.end(), [](const WorkspaceEdit& edit) {
                  return edit.kind == EditKind::Setting && !edit.label.empty() && edit.before != edit.after;
              }),
              "change_log_records_setting_edits");
        verify_every_writable_setting();
        verify_skipped_confirmations();
        verify_preset_settings();
        check(initial.plates.size() >= 2, "initial_snapshot_has_multiple_plates");
        check(initial.active_plate.has_value(), "initial_snapshot_has_active_plate");
        check(object_count(initial) == 2, "initial_snapshot_has_two_objects");
        check(same_ids(initial, m_workspace->snapshot()), "stable_snapshot_ids_within_session");

        verify_outline(initial);

        m_first = initial.plates.front().objects.front().id;
        for (const WorkspacePlate& plate : initial.plates)
            for (const WorkspaceObject& object : plate.objects)
                if (object.id != m_first)
                    m_second = object.id;
        check(static_cast<bool>(m_first) && static_cast<bool>(m_second), "stable_object_ids_discovered");

        const std::size_t edits_before_selection = m_edits.size();
        const std::size_t before_adapter_selection = m_changes.size();
        check(m_workspace->select_object(m_first).succeeded(), "adapter_selection_command");
        check(m_changes.size() == before_adapter_selection + 1 &&
                  has_reason(m_changes.back().reasons, WorkspaceChangeReasons::Selection),
              "adapter_selection_observed_once");

        const std::size_t second_index_now = model_index(m_second);
        const std::size_t before_native_selection = m_changes.size();
        check(second_index_now != invalid_index && m_plater->select_object(second_index_now), "native_selection_command");
        check(m_changes.size() == before_native_selection + 1 &&
                  has_reason(m_changes.back().reasons, WorkspaceChangeReasons::Selection),
              "native_selection_observed_by_adapter");
        // Selection records "!"-named or Selection-type undo steps; neither is
        // a real edit.
        check(m_edits.size() == edits_before_selection, "selection_is_not_a_change_log_edit");

        const std::size_t edits_before_rename = m_edits.size();
        check(m_workspace->rename_object(m_first, "Adapter Renamed").succeeded(), "adapter_rename");
        check(find_object(m_workspace->snapshot(), m_first)->name == "Adapter Renamed", "adapter_rename_projected");
        const auto steps_since = [this](std::size_t from) {
            return std::count_if(m_edits.begin() + static_cast<std::ptrdiff_t>(from), m_edits.end(),
                                 [](const WorkspaceEdit& edit) { return edit.kind == EditKind::Step; });
        };
        check(steps_since(edits_before_rename) == 1, "rename_is_one_change_log_step");
        const std::string rename_step = m_edits.empty() ? std::string() : m_edits.back().label;
        const std::size_t before_adapter_undo = m_changes.size();
        check(m_workspace->undo().succeeded(), "rename_undo");
        check(!m_edits.empty() && m_edits.back().kind == EditKind::Undo && m_edits.back().label == rename_step,
              "undo_is_logged_with_the_step_undone");
        check(m_changes.size() == before_adapter_undo + 1 &&
                  has_reason(m_changes.back().reasons, WorkspaceChangeReasons::History),
              "adapter_undo_observed_once");
        check(find_object(m_workspace->snapshot(), m_first)->name != "Adapter Renamed", "rename_undo_projected");
        const std::size_t before_adapter_redo = m_changes.size();
        check(m_workspace->redo().succeeded(), "rename_redo");
        check(!m_edits.empty() && m_edits.back().kind == EditKind::Redo && m_edits.back().label == rename_step,
              "redo_is_logged_with_the_step_redone");
        check(m_changes.size() == before_adapter_redo + 1 &&
                  has_reason(m_changes.back().reasons, WorkspaceChangeReasons::History),
              "adapter_redo_observed_once");
        check(find_object(m_workspace->snapshot(), m_first)->name == "Adapter Renamed", "rename_redo_projected");

        const CommandResult duplicate = m_workspace->duplicate_object(m_first);
        check(duplicate.succeeded() && duplicate.object_id.has_value(), "adapter_duplicate_returns_id");
        m_duplicate = duplicate.object_id.value_or(ObjectId());
        check(find_object(m_workspace->snapshot(), m_duplicate) != nullptr, "duplicate_id_resolves");
        check(m_workspace->undo().succeeded(), "duplicate_undo");
        check(find_object(m_workspace->snapshot(), m_duplicate) == nullptr, "duplicate_undo_removes_id");
        check(m_workspace->redo().succeeded(), "duplicate_redo");
        check(find_object(m_workspace->snapshot(), m_duplicate) != nullptr, "duplicate_redo_restores_same_id");

        check(m_workspace->remove_object(m_duplicate).succeeded(), "adapter_remove");
        check(m_workspace->select_object(m_duplicate).error == WorkspaceError::StaleId, "removed_id_is_stale");
        check(m_workspace->undo().succeeded(), "remove_undo");
        check(find_object(m_workspace->snapshot(), m_duplicate) != nullptr, "remove_undo_restores_id");
        check(m_workspace->redo().succeeded(), "remove_redo");
        check(find_object(m_workspace->snapshot(), m_duplicate) == nullptr, "remove_redo_projects_removal");

        const std::size_t native_index = model_index(m_second);
        const std::size_t before_native_rename = m_changes.size();
        check(native_index != invalid_index && m_plater->rename_object(native_index, "Native Renamed"), "native_rename_command");
        check(m_changes.size() == before_native_rename + 1 &&
                  has_reason(m_changes.back().reasons, WorkspaceChangeReasons::Contents),
              "native_content_change_observed");
        const std::size_t before_native_undo = m_changes.size();
        m_plater->undo();
        check(m_changes.size() == before_native_undo + 1 &&
                  has_reason(m_changes.back().reasons, WorkspaceChangeReasons::History),
              "native_undo_observed_once");
        check(find_object(m_workspace->snapshot(), m_second)->name != "Native Renamed", "native_undo_projected");
        const std::size_t before_native_redo = m_changes.size();
        m_plater->redo();
        check(m_changes.size() == before_native_redo + 1 &&
                  has_reason(m_changes.back().reasons, WorkspaceChangeReasons::History),
              "native_redo_observed_once");
        check(find_object(m_workspace->snapshot(), m_second)->name == "Native Renamed", "native_redo_projected");

        // Switching the active plate records a "select partplate!" step,
        // which the "!" rule excludes: not an edit.
        const std::size_t edits_before_plate_switch = m_edits.size();
        m_plater->select_plate(1);
        m_plater->select_plate(0);
        check(m_edits.size() == edits_before_plate_switch, "plate_switch_is_not_a_change_log_edit");

        // Mirror reaches no project-state notification of its own; the undo
        // step it records is what the change log reads.
        check(m_workspace->select_object(m_first).succeeded(), "select_for_mirror");
        const std::size_t edits_before_mirror = m_edits.size();
        m_plater->mirror(X);
        check(steps_since(edits_before_mirror) == 1, "mirror_is_one_change_log_step");

        // The transform check below starts from no selection, as it did
        // before these checks existed.
        m_plater->deselect_all();

        const bool was_shown = m_plater->IsShown();
        m_plater->Show(false);
        check(!m_plater->can_undo(), "legacy_history_gate_hidden");
        check(m_workspace->snapshot().can_undo, "model_history_available_when_legacy_panel_hidden");
        m_plater->Show(was_shown);

        check(m_workspace->select_object(m_first).succeeded(), "select_for_transform");
        m_transform_events_before = transform_event_count();
        Selection& selection = m_plater->canvas3D()->get_selection();
        selection.setup_cache();
        selection.translate(Vec3d(3.0, 0.0, 0.0), TransformationType::World);
        m_plater->canvas3D()->do_move("JusPrin integration move");
    }

    // The projects folder is made by the first saved version. Until then a new
    // data folder has none, which is no projects rather than a folder that
    // could not be read. A file where the folder belongs still cannot be read.
    void verify_projects_folder_before_first_save()
    {
        auto* shell = Slic3r::GUI::JusPrin::installed_shell();
        auto* autosave = shell ? shell->autosave() : nullptr;
        check(autosave != nullptr, "first_run_autosave_available");
        if (autosave == nullptr)
            return;
        const auto root = std::filesystem::path(data_dir()) / "jusprin" / "projects";
        check(!std::filesystem::exists(root), "first_run_has_no_projects_folder");
        const auto projects = read_saved_projects(*autosave);
        check(projects && projects->empty(), "first_run_lists_no_projects");
        const auto matches = autosave->projects_for_source(std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl");
        check(matches.empty(), "first_run_source_matches_no_projects");

        std::filesystem::create_directories(root.parent_path());
        std::ofstream(root, std::ios::binary) << "not a folder";
        check(!read_saved_projects(*autosave), "projects_file_instead_of_folder_is_unreadable");
        std::filesystem::remove(root);
    }

    void verify_selection_tail_redo()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "redo_tail_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        const std::vector<size_t> loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{cube}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(loaded.size() == 1, "redo_tail_cube_loaded");
        check(m_plater->rename_object(0, "Redo Tail Renamed"), "redo_tail_rename_succeeds");
        m_plater->deselect_all();
        check(m_plater->undo_project(), "redo_tail_undo_succeeds");
        check(m_plater->model().objects.front()->name != "Redo Tail Renamed", "redo_tail_undo_restores_name");
        check(m_plater->redo_project(), "redo_tail_redo_succeeds");
        check(m_plater->model().objects.front()->name == "Redo Tail Renamed", "redo_tail_redo_restores_name");
    }

    void verify_cross_plate_duplicate()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "duplicate_plate_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        const std::vector<size_t> loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{cube}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(loaded.size() == 1, "duplicate_plate_cube_loaded");
        PartPlateList& plates = m_plater->get_partplate_list();
        check(plates.create_plate(true) == 1, "duplicate_plate_second_plate_created");
        check(plates.select_plate(1) == 0, "duplicate_plate_second_plate_selected");
        const int duplicate = m_plater->duplicate_object(0);
        check(duplicate == 1, "duplicate_plate_object_created");
        check(duplicate >= 0 && plates.get_plate(1)->contain_instance(duplicate, 0),
              "duplicate_plate_uses_current_plate");
    }

    // Orca splits a multi-volume object part by part, so two shells in one
    // solid part stay together once it has a modifier. Plater then shows its
    // dialog and changes nothing, which the tool used to report as success
    // with the model's last object as the piece.
    void verify_split_of_one_part_with_a_modifier()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "split_modifier_new_project");
        TriangleMesh shells(its_make_cube(10, 10, 10));
        TriangleMesh second(its_make_cube(10, 10, 10));
        second.translate(30, 0, 0);
        shells.merge(second);
        const fs::path file = fs::temp_directory_path() / fs::unique_path("jusprin-two-shells-%%%%.stl");
        check(shells.write_binary(file.string().c_str()), "split_modifier_file_written");
        const auto loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{file.string()}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        boost::system::error_code removed;
        fs::remove(file, removed);
        check(loaded.size() == 1, "split_modifier_object_loaded");
        Model& model = m_plater->model();
        model.objects[0]->add_volume(TriangleMesh(its_make_cube(5, 5, 5)), ModelVolumeType::PARAMETER_MODIFIER);
        m_plater->canvas3D()->reload_scene(true, true);
        OrcaWorkspaceAdapter adapter(*m_plater);
        const ObjectId id = adapter.snapshot().plates[0].objects.front().id;
        DivideRequest request;
        request.mode = DivideRequest::Mode::Shells;
        DivideResult result;
        const CommandResult previewed = adapter.preview_divide(id, request, result);
        std::cout << "split with a modifier, preview: " << previewed.message << std::endl;
        check(!previewed.succeeded(), "split_modifier_preview_refuses");
        // Asked only once refused: the split itself would wait on the dialog.
        if (previewed.succeeded())
            return;
        check(!adapter.divide_object(id, request, result).succeeded(), "split_modifier_divide_refuses");
        check(model.objects.size() == 1, "split_modifier_leaves_the_object_alone");
        request.as_parts = true;
        check(adapter.divide_object(id, request, result).succeeded() && result.pieces.size() == 2, "split_modifier_shells_parts_splits_it");
    }

    // object_add_shape against Orca's model: a negative-part cylinder and a
    // solid box land where they were asked, on an object that is turned, as
    // the object list's Add Part and Add Negative Part make them; one project
    // Undo takes both away; a solid part unbinds the object's regions and a
    // hole does not; a refused call changes nothing.
    void verify_add_shapes()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "shapes_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        const auto loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{cube}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(loaded.size() == 1, "shapes_cube_loaded");
        if (loaded.size() != 1)
            return;
        ModelObject& object = *m_plater->model().objects[0];
        // Turned 45 degrees and scaled, so a box carried in the part's own
        // axes would come out larger than asked.
        object.instances[0]->set_rotation(Vec3d(0, 0, PI / 4));
        object.instances[0]->set_scaling_factor(Vec3d(1.5, 1.5, 1.5));
        object.ensure_on_bed();
        m_plater->changed_object(0);
        OrcaWorkspaceAdapter adapter(*m_plater);
        const ObjectId id = adapter.snapshot().plates[0].objects.front().id;
        const BoundingBoxf3 before = object.instance_bounding_box(0);
        const Vec3d center = before.center();
        const std::size_t volumes_before = object.volumes.size();

        RegionRecord bound;
        bound.id          = "r1";
        bound.kind        = "reinforce";
        bound.session     = adapter.snapshot().session.value();
        bound.object      = object.id().id;
        bound.object_name = object.name;
        bound.part_facets = {object.volumes.front()->mesh().facets_count()};
        bound.geometry.type = "object";
        check(adapter.region_status({bound}).front().object.has_value(), "shapes_region_bound_before");

        ShapeRequest hole;
        hole.type           = "negative_part";
        hole.shape.type     = "cylinder";
        hole.shape.center   = {center.x(), center.y(), center.z()};
        hole.shape.normal   = {0, 0, 1};
        hole.shape.diameter = 5;
        hole.shape.length   = before.size().z() + 2;
        ShapeRequest block;
        block.type        = "part";
        block.shape.type  = "box";
        block.shape.center = {center.x() + before.size().x() / 2 + 4, center.y(), 2};
        block.shape.size   = {10, 6, 4};

        ShownDialogs dialogs;
        dialogs.Register();
        std::vector<AddedPart> added;
        const CommandResult holed = adapter.add_shapes(id, {hole}, added);
        check(holed.succeeded() && added.size() == 1, "shapes_hole_added");
        check(adapter.region_status({bound}).front().object.has_value(), "shapes_hole_keeps_regions_bound");
        const CommandResult blocked = adapter.add_shapes(id, {block}, added);
        dialogs.Unregister();
        check(dialogs.titles.empty(), "shapes_show_no_dialog");
        check(blocked.succeeded() && added.size() == 1, "shapes_part_added");
        check(!adapter.region_status({bound}).front().object.has_value(), "shapes_part_unbinds_regions");
        check(object.volumes.size() == volumes_before + 2, "shapes_two_volumes_added");
        if (object.volumes.size() != volumes_before + 2)
            return;

        const auto world_box = [&object](const ModelVolume& volume) {
            return volume.mesh().transformed_bounding_box(object.instances[0]->get_matrix() * volume.get_matrix());
        };
        const auto close_to = [](const Vec3d& a, const Vec3d& b, double tolerance) { return (a - b).cwiseAbs().maxCoeff() <= tolerance; };
        const ModelVolume* negative = nullptr;
        const ModelVolume* solid    = nullptr;
        for (const ModelVolume* volume : object.volumes) {
            if (volume->type() == ModelVolumeType::NEGATIVE_VOLUME) negative = volume;
            if (volume->is_model_part() && volume->name == "Generic-Cube") solid = volume;
        }
        check(negative != nullptr && negative->name == "Generic-Cylinder", "shapes_negative_part_is_orca_negative_volume");
        check(solid != nullptr, "shapes_box_is_orca_model_part");
        if (negative == nullptr || solid == nullptr)
            return;
        check(added.front().id == solid->id().id && added.front().type == "part", "shapes_result_names_the_new_part");
        const BoundingBoxf3 hole_box = world_box(*negative);
        std::cout << "shapes: hole " << hole_box.min.transpose() << " to " << hole_box.max.transpose() << std::endl;
        check(close_to(hole_box.center(), center, 0.01) && std::abs(hole_box.size().z() - hole.shape.length) < 0.01 &&
                  std::abs(hole_box.size().x() - 5) < 0.05,
              "shapes_hole_is_where_it_was_asked");
        const BoundingBoxf3 box = world_box(*solid);
        std::cout << "shapes: box " << box.min.transpose() << " to " << box.max.transpose() << std::endl;
        check(close_to(box.size(), Vec3d(10, 6, 4), 0.001) && close_to(box.center(), Vec3d(block.shape.center[0], block.shape.center[1], 2), 0.001),
              "shapes_box_is_the_box_asked_for_on_a_turned_object");
        check(negative->config.opt_int("extruder") == 0 && negative->source.is_from_builtin_objects &&
                  solid->source.is_from_builtin_objects,
              "shapes_volumes_set_up_as_the_object_list_does");

        check(adapter.undo().succeeded(), "shapes_undo_succeeds");
        check(m_plater->model().objects[0]->volumes.size() == volumes_before + 1, "shapes_undo_removes_the_last_call");
        check(adapter.undo().succeeded(), "shapes_second_undo_succeeds");
        check(m_plater->model().objects[0]->volumes.size() == volumes_before, "shapes_undo_removes_the_hole");
        const auto negatives = [this] {
            std::size_t count = 0;
            for (const ModelVolume* volume : m_plater->model().objects[0]->volumes)
                count += volume->type() == ModelVolumeType::NEGATIVE_VOLUME;
            return count;
        };
        check(negatives() == 0, "shapes_no_negative_part_after_undo");

        // Both shapes in one call are one undo step.
        check(adapter.add_shapes(id, {hole, block}, added).succeeded() && added.size() == 2, "shapes_two_in_one_call");
        check(adapter.undo().succeeded() && m_plater->model().objects[0]->volumes.size() == volumes_before, "shapes_one_call_is_one_undo_step");

        ShapeRequest away = hole;
        away.shape.center = {center.x() + 200, center.y(), center.z()};
        const std::uint64_t revision = adapter.snapshot().revision;
        const CommandResult refused = adapter.add_shapes(id, {block, away}, added);
        std::cout << "shapes: refused: " << refused.message << std::endl;
        check(refused.error == WorkspaceError::InvalidArgument && added.empty(), "shapes_hole_outside_is_refused");
        check(m_plater->model().objects[0]->volumes.size() == volumes_before && adapter.snapshot().revision == revision,
              "shapes_refused_call_changes_nothing");
    }

    void verify_plate_membership_after_cut()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "cut_plate_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        const auto loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{cube}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(loaded.size() == 1, "cut_plate_cube_loaded");
        check(m_plater->duplicate_object(0) == 1, "cut_plate_second_object_created");
        PartPlateList& plates = m_plater->get_partplate_list();
        check(plates.create_plate(true) == 1, "cut_plate_second_plate_created");
        check(plates.add_to_plate(1, 0, 1) == 0, "cut_plate_second_object_moved");
        check(plates.get_plate(0)->add_instance(0, 0, true) == 0, "cut_plate_first_object_centered");
        m_plater->canvas3D()->reload_scene(true, true);
        OrcaWorkspaceAdapter adapter(*m_plater);
        const auto snapshot = adapter.snapshot();
        const ObjectId first = snapshot.plates[0].objects.front().id;
        const auto survivor_id = m_plater->model().objects[1]->id().id;
        const Vec3d center = m_plater->model().objects[0]->instance_bounding_box(0).center();
        DivideRequest request;
        request.point = Vec3{center.x(), center.y(), center.z()};
        DivideResult divided;
        check(adapter.divide_object(first, request, divided).succeeded(), "cut_plate_divide_succeeds");
        const auto check_membership = [this, &plates](const std::string& label) {
            std::vector<int> live;
            for (std::size_t index = 0; index < m_plater->model().objects.size(); ++index)
                live.push_back(plates.find_instance(static_cast<int>(index), 0));
            plates.reload_all_objects();
            bool equal = true;
            for (std::size_t index = 0; index < live.size(); ++index)
                equal &= live[index] == plates.find_instance(static_cast<int>(index), 0);
            check(equal, label + "_membership_matches_rebuild");
        };
        const auto& objects = m_plater->model().objects;
        const auto survivor = std::find_if(objects.begin(), objects.end(), [survivor_id](const ModelObject* object) {
            return object->id().id == survivor_id;
        });
        check(survivor != objects.end(), "cut_plate_survivor_exists");
        if (survivor != objects.end()) {
            const int index = static_cast<int>(std::distance(objects.begin(), survivor));
            check(plates.find_instance(index, 0) == 1, "cut_plate_survivor_stays_on_second_plate");
        }
        check_membership("cut_plate");
        check(adapter.undo().succeeded(), "cut_plate_undo_succeeds");
        check_membership("cut_plate_undo");
        check(adapter.redo().succeeded(), "cut_plate_redo_succeeds");
        check_membership("cut_plate_redo");
    }

    void verify_local_versions()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "versions_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        const auto loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{cube}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(loaded.size() == 1, "versions_cube_loaded");
        ProjectVersionStore store(std::filesystem::path(data_dir()) / "version-test", "p-harness");
        std::string document_state = "{\"project\":{\"projectId\":\"p-harness\"},\"attachments\":[]}";
        const auto capture = [this, &store, &document_state](const std::string& label) {
            const std::string id = ProjectVersionStore::new_id();
            const std::filesystem::path metadata = store.pending_metadata_path(id);
            check(m_plater->export_3mf(fs::path(metadata.string()), SaveStrategy::Backup | SaveStrategy::Silence) >= 0,
                  "versions_metadata_" + label);
            auto frozen = store.freeze(m_plater->model(), id, 1, document_state, "", label);
            const std::size_t changed = frozen.changed_objects.size();
            store.publish(std::move(frozen));
            return std::make_pair(id, changed);
        };
        const auto initial = capture("initial");
        check(initial.second == 1, "versions_initial_writes_one_resource");
        const auto version_root = std::filesystem::path(data_dir()) / "version-test" / "p-harness" / "versions";
        check(!std::filesystem::exists(version_root / initial.first / "state.json"),
              "versions_do_not_copy_current_document");
        const std::string live_state = "{\"project\":{\"projectId\":\"p-harness\"},\"attachments\":[],\"draft\":\"partial reply\"}";
        store.publish_document(live_state);
        document_state = live_state;
        const auto current_document = store.materialize(initial.first);
        check(store.history().size() == 1 && current_document.semantic_state == live_state,
              "versions_current_document_advances_without_model_version");
        store.remove_materialization(current_document);
        const std::string unchanged_id = ProjectVersionStore::new_id();
        const auto unchanged_metadata = store.pending_metadata_path(unchanged_id);
        check(m_plater->export_3mf(fs::path(unchanged_metadata.string()), SaveStrategy::Backup | SaveStrategy::Silence) >= 0,
              "versions_unchanged_model_metadata_captured");
        const auto unchanged = store.freeze(m_plater->model(), unchanged_id, 2, document_state, "", "semantic-only");
        check(store.unchanged(unchanged), "versions_document_update_does_not_change_checkpoint_equality");
        store.discard(unchanged);
        // Region annotations label the model, so each version records the
        // list it was saved with, a change to it is a new version, and a
        // restore gets the version's own list back.
        check(store.history().front().regions == nlohmann::json::array(), "versions_record_their_regions");
        const auto initial_materialized = store.materialize(initial.first);
        check(initial_materialized.regions == nlohmann::json::array(), "versions_materialize_their_regions");
        store.remove_materialization(initial_materialized);
        nlohmann::json regioned_state = nlohmann::json::parse(document_state);
        regioned_state["regions"] = nlohmann::json::array({{{"id", "r-1"}, {"kind", "reinforce"}, {"seq", 4}}});
        const std::string regioned_id = ProjectVersionStore::new_id();
        check(m_plater->export_3mf(fs::path(store.pending_metadata_path(regioned_id).string()),
                                   SaveStrategy::Backup | SaveStrategy::Silence) >= 0,
              "versions_regioned_metadata_captured");
        auto regioned = store.freeze(m_plater->model(), regioned_id, 2, regioned_state.dump(), "", "regions");
        check(!store.unchanged(regioned) && regioned.version.regions == regioned_state["regions"],
              "versions_region_change_is_a_new_version");
        store.discard(regioned);
        store.publish_document(document_state);
        check(m_plater->rename_object(0, "Renamed cube"), "versions_rename");
        const auto renamed = capture("renamed");
        check(renamed.second == 0, "versions_rename_reuses_resource");
        check(!std::filesystem::exists(version_root / renamed.first / "state.json"),
              "versions_renamed_checkpoint_has_no_document_copy");
        const auto historical_document = store.materialize(initial.first);
        check(historical_document.semantic_state == live_state,
              "versions_history_uses_current_document_after_model_publish");
        store.remove_materialization(historical_document);
        const auto versions = store.history();
        check(versions.size() == 2 && versions[0].objects[0].resource.id == versions[1].objects[0].resource.id,
              "versions_share_immutable_resource");
        bool second_writer_refused = false;
        try {
            ProjectVersionStore second(std::filesystem::path(data_dir()) / "version-test", "p-harness");
        } catch (const std::exception&) {
            second_writer_refused = true;
        }
        check(second_writer_refused, "versions_concurrent_writer_refused");
        // A project nothing was saved for gets its folder on the first write,
        // which refuses a project another instance saved in the meantime.
        const auto store_root = std::filesystem::path(data_dir()) / "version-test";
        {
            ProjectVersionStore untouched(store_root, "p-untouched");
            check(!std::filesystem::exists(store_root / "p-untouched"), "versions_untouched_project_has_no_folder");
        }
        check(!std::filesystem::exists(store_root / "p-untouched"), "versions_closed_untouched_project_leaves_no_folder");
        {
            const std::string raced_state = "{\"project\":{\"projectId\":\"p-raced\"},\"attachments\":[]}";
            ProjectVersionStore late(store_root, "p-raced");
            {
                ProjectVersionStore early(store_root, "p-raced");
                early.publish_document(raced_state);
            }
            bool late_write_refused = false;
            try {
                late.publish_document(raced_state);
            } catch (const std::exception&) {
                late_write_refused = true;
            }
            check(late_write_refused, "versions_first_write_refuses_another_instances_save");
        }
        const auto resource = std::filesystem::path(data_dir()) / "version-test" / "p-harness" / "resources" /
                              (versions[0].objects[0].resource.id + ".zip");
        const auto original_resource = resource.string() + ".original";
        std::filesystem::copy_file(resource, original_resource);
        const auto rejects_resource = [&store, &initial] {
            try {
                store.materialize(initial.first);
                return false;
            } catch (const std::exception&) {
                return true;
            }
        };
        {
            std::ofstream broken(resource, std::ios::binary | std::ios::trunc);
            broken << "invalid zip";
        }
        check(rejects_resource(), "versions_corrupt_resource_refused");
        std::filesystem::remove(resource);
        check(rejects_resource(), "versions_missing_resource_refused");
        mz_zip_archive incomplete;
        mz_zip_zero_struct(&incomplete);
        check(open_zip_writer(&incomplete, resource.u8string()), "versions_meshless_zip_created");
        const std::string meshless = "<model xmlns=\"http://schemas.microsoft.com/3dmanufacturing/core/2015/02\"/>";
        const bool meshless_written = mz_zip_writer_add_mem(&incomplete,
            versions[0].objects[0].resource.entry.c_str(), meshless.data(), meshless.size(), MZ_DEFAULT_COMPRESSION) &&
            mz_zip_writer_finalize_archive(&incomplete);
        close_zip_writer(&incomplete);
        check(meshless_written && rejects_resource(), "versions_valid_zip_without_mesh_refused");
        std::filesystem::copy_file(original_resource, resource, std::filesystem::copy_options::overwrite_existing);
        std::filesystem::remove(original_resource);
        store.pin(initial.first);
        store.prune(1, 1024 * 1024);
        check(store.history().size() == 2, "versions_pin_survives_prune");
        const auto pins = std::filesystem::path(data_dir()) / "version-test" / "p-harness" / "pins.json";
        const auto read_pins = [&pins] {
            std::ifstream in(pins);
            return nlohmann::json::parse(in);
        };
        check(read_pins() == nlohmann::json{{"schema", 1}, {"versions", {initial.first}}}, "versions_pins_numbered");
        // Builds before pins.json had a number wrote only the list.
        std::ofstream(pins, std::ios::trunc) << nlohmann::json::array({initial.first}).dump();
        store.prune(1, 1024 * 1024);
        check(store.history().size() == 2, "versions_unnumbered_pin_survives_prune");
        // A newer build's pins are neither dropped by a prune nor overwritten.
        std::ofstream(pins, std::ios::trunc) << nlohmann::json{{"schema", 2}, {"versions", {initial.first}}}.dump();
        bool newer_refused = false;
        try {
            store.pin(initial.first);
        } catch (const NewerFormatError&) {
            newer_refused = true;
        }
        check(newer_refused && read_pins().at("schema") == 2, "versions_newer_pins_refused");
        std::ofstream(pins, std::ios::trunc) << nlohmann::json{{"schema", 1}, {"versions", {initial.first}}, {"note", "kept"}}.dump();
        store.pin(initial.first);
        check(read_pins().value("note", "") == "kept", "versions_pin_keeps_unknown_fields");
        store.begin_chat_restore(renamed.first, initial.first, "c-1");
        check(std::filesystem::exists(std::filesystem::path(data_dir()) / "version-test" / "p-harness" /
                                      "chat-restore.pending.json"), "versions_chat_restore_marker_durable");
        store.finish_chat_restore();
        check(!std::filesystem::exists(std::filesystem::path(data_dir()) / "version-test" / "p-harness" /
                                       "chat-restore.pending.json"), "versions_chat_restore_marker_cleared");
        const auto restored = store.materialize(initial.first);
        check(restored.semantic_state == live_state,
              "versions_restore_keeps_current_document");
        m_plater->reset();
        const auto reloaded = m_plater->load_files({fs::path(restored.metadata.string()), fs::path(restored.absent_original.string())},
            LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Restore, false);
        check(!reloaded.empty() && m_plater->model().objects.size() == 1 &&
              m_plater->model().objects[0]->name != "Renamed cube", "versions_restore_original_model");
        check(m_plater->new_project(true, true) != wxID_CANCEL, "versions_release_restored_project");
        store.remove_materialization(restored);
        const auto empty = capture("empty");
        check(empty.second == 0, "versions_empty_writes_no_resources");
        store.publish_document(live_state);
        // Only the current version and pinned ones survive a prune.
        store.prune(1, 1024 * 1024);
        const auto kept = store.history();
        const auto kept_id = [&kept](const std::string& id) {
            return std::any_of(kept.begin(), kept.end(), [&id](const auto& version) { return version.id == id; });
        };
        check(kept.size() == 2 && kept_id(initial.first) && kept_id(empty.first) && !kept_id(renamed.first),
              "versions_prune_keeps_only_current_and_pinned");
        const auto empty_restore = store.materialize(empty.first);
        struct Dialogs : UnansweredDialogObserver {
            int count{0};
            int Enter(wxDialog*) override { ++count; return wxID_CANCEL; }
        } dialogs;
        dialogs.Register();
        m_plater->reset();
        m_plater->load_files({fs::path(empty_restore.metadata.string()), fs::path(empty_restore.absent_original.string())},
            LoadStrategy::Restore | LoadStrategy::AllowEmpty, false);
        dialogs.Unregister();
        check(m_plater->model().objects.empty() && dialogs.count == 0, "versions_empty_restores_without_warning");
        check(m_plater->new_project(true, true) != wxID_CANCEL, "versions_release_empty_project");
        store.remove_materialization(empty_restore);
    }

    void verify_reopened_local_versions()
    {
        const auto root = std::filesystem::path(data_dir()) / "version-test" / "p-harness";
        std::filesystem::create_directories(root / "pending" / "interrupted-write");
        std::filesystem::create_directories(root / "versions" / "uncommitted-version");
        std::filesystem::create_directories(root / "materialized" / "stale-restore");
        std::ofstream(root / "current-state.pending") << "interrupted state write";
        std::ofstream(root / "chat-restore.pending.json") << "{}";
        // A per-edit record that builds up to 2.0.1 wrote.
        std::filesystem::create_directories(root / "operations");
        std::ofstream(root / "operations" / "t-1.json") << "{}";
        bool interrupted_restore_refused = false;
        try {
            ProjectVersionStore blocked(root.parent_path(), "p-harness");
        } catch (const std::exception& error) {
            interrupted_restore_refused = std::string(error.what()).find("interrupted chat restoration") != std::string::npos;
        }
        check(interrupted_restore_refused && std::filesystem::exists(root / "chat-restore.pending.json"),
              "versions_restart_blocks_interrupted_chat_restore");
        std::filesystem::remove(root / "chat-restore.pending.json");
        ProjectVersionStore reopened(root.parent_path(), "p-harness");
        const auto versions = reopened.history();
        check(!std::filesystem::exists(root / "pending" / "interrupted-write") &&
              !std::filesystem::exists(root / "versions" / "uncommitted-version") &&
              !std::filesystem::exists(root / "materialized" / "stale-restore") &&
              !std::filesystem::exists(root / "current-state.pending"),
              "versions_restart_removes_uncommitted_work");
        check(!std::filesystem::exists(root / "operations"), "versions_restart_removes_old_edit_records");
        check(versions.size() == 2 && reopened.head_id() == versions.back().id,
              "versions_restart_reads_committed_history");
        const auto current_document = reopened.materialize(reopened.head_id());
        check(current_document.semantic_state.find("partial reply") != std::string::npos,
              "versions_restart_reads_current_document_overlay");
        reopened.remove_materialization(current_document);
        if (!versions.empty()) {
            const auto earlier = reopened.materialize(versions.front().id);
            check(!earlier.empty && std::filesystem::is_regular_file(earlier.metadata),
                  "versions_restart_keeps_earlier_resource");
            reopened.remove_materialization(earlier);
        }
    }

    void verify_paint_version_resources()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "paint_versions_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        check(m_plater->load_files(std::vector<boost::filesystem::path>{cube},
              LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false).size() == 1,
              "paint_versions_cube_loaded");
        ProjectVersionStore store(std::filesystem::path(data_dir()) / "version-test", "p-paints");
        const auto capture = [this, &store](const std::string& label) {
            const std::string id = ProjectVersionStore::new_id();
            const auto metadata = store.pending_metadata_path(id);
            check(m_plater->export_3mf(fs::path(metadata.string()), SaveStrategy::Backup | SaveStrategy::Silence) >= 0,
                  "paint_versions_metadata_" + label);
            auto frozen = store.freeze(m_plater->model(), id, store.history().size() + 1,
                                       "{\"project\":{\"projectId\":\"p-paints\"},\"attachments\":[]}", "", label);
            const auto changed = frozen.changed_objects.size();
            store.publish(std::move(frozen));
            return changed;
        };
        check(capture("initial") == 1, "paint_versions_initial_resource");
        ModelVolume& volume = *m_plater->model().objects[0]->volumes[0];
        std::array<FacetsAnnotation*, 4> layers{
            &volume.supported_facets, &volume.seam_facets,
            &volume.mmu_segmentation_facets, &volume.fuzzy_skin_facets};
        const std::array<std::string, 4> names{"support", "seam", "material", "fuzzy"};
        for (std::size_t index = 0; index < layers.size(); ++index) {
            TriangleSelector selector(volume.mesh());
            selector.set_facet(0, EnforcerBlockerType::ENFORCER);
            check(layers[index]->set(selector), "paint_versions_" + names[index] + "_applied");
            check(capture(names[index]) == 1, "paint_versions_" + names[index] + "_rewrites_resource");
        }
        std::array<std::string, 4> expected;
        for (std::size_t index = 0; index < layers.size(); ++index)
            expected[index] = layers[index]->get_triangle_as_string(0);
        const auto export_dir = std::filesystem::path(data_dir()) / "version-test";
        const auto staged_export = export_dir / "verified-export.pending.3mf";
        const auto final_export = export_dir / "verified-export.3mf";
        {
            std::ofstream old(final_export, std::ios::binary);
            old << "old output";
        }
        check(m_plater->export_3mf(fs::path(staged_export.string()),
                                  SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::SkipAuxiliary) >= 0,
              "paint_versions_export_staged");
        ProjectVersionStore::publish_export_archive(staged_export, final_export);
        check(std::filesystem::is_regular_file(final_export) && !std::filesystem::exists(staged_export),
              "paint_versions_export_verified_and_replaced");
        const auto restored = store.materialize(store.head_id());
        m_plater->reset();
        const auto loaded = m_plater->load_files({fs::path(restored.metadata.string()), fs::path(restored.absent_original.string())},
            LoadStrategy::Restore, false);
        check(!loaded.empty() && m_plater->model().objects.size() == 1, "paint_versions_reloaded");
        if (!m_plater->model().objects.empty()) {
            const ModelVolume& actual = *m_plater->model().objects[0]->volumes[0];
            const std::array<const FacetsAnnotation*, 4> reloaded{
                &actual.supported_facets, &actual.seam_facets,
                &actual.mmu_segmentation_facets, &actual.fuzzy_skin_facets};
            for (std::size_t index = 0; index < reloaded.size(); ++index)
                check(reloaded[index]->get_triangle_as_string(0) == expected[index],
                      "paint_versions_" + names[index] + "_restored");
        }
        check(m_plater->new_project(true, true) != wxID_CANCEL, "paint_versions_release_project");
        store.remove_materialization(restored);
    }

    // A version saves its changed objects through OrcaSlicer's 3MF writer
    // without the print settings. The writer looks up the printer's pause and
    // template G-code for those layer actions, so a project holding one used
    // to crash every save (JUSPRIN-APP-13). The actions are saved with the
    // project's metadata, and a restore must bring them back.
    void verify_pause_layer_version()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "pause_versions_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        check(m_plater->load_files(std::vector<boost::filesystem::path>{cube},
              LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false).size() == 1,
              "pause_versions_cube_loaded");
        CustomGCode::Info& actions = m_plater->model().plates_custom_gcodes[0];
        actions.mode = CustomGCode::Mode::SingleExtruder;
        actions.gcodes = {CustomGCode::Item{5.0, CustomGCode::PausePrint, 1, "", "pause"},
                          CustomGCode::Item{10.0, CustomGCode::Template, 1, "", "template"}};
        const CustomGCode::Info expected = actions;
        ProjectVersionStore store(std::filesystem::path(data_dir()) / "version-test", "p-pause");
        const std::string id = ProjectVersionStore::new_id();
        check(m_plater->export_3mf(fs::path(store.pending_metadata_path(id).string()), SaveStrategy::Backup | SaveStrategy::Silence) >= 0,
              "pause_versions_metadata");
        auto frozen = store.freeze(m_plater->model(), id, 1, "{\"project\":{\"projectId\":\"p-pause\"},\"attachments\":[]}", "", "pause");
        check(frozen.changed_objects.size() == 1, "pause_versions_object_changed");
        bool published = false;
        try {
            store.publish(std::move(frozen));
            published = true;
        } catch (const std::exception& error) {
            std::cerr << "pause version publish failed: " << error.what() << '\n';
        }
        check(published, "pause_versions_published");
        if (!published)
            return;
        const auto restored = store.materialize(store.head_id());
        m_plater->reset();
        const auto loaded = m_plater->load_files({fs::path(restored.metadata.string()), fs::path(restored.absent_original.string())},
            LoadStrategy::Restore, false);
        check(!loaded.empty() && m_plater->model().objects.size() == 1, "pause_versions_reloaded");
        const auto& plates = m_plater->model().plates_custom_gcodes;
        check(plates.count(0) == 1 && plates.at(0).gcodes == expected.gcodes, "pause_versions_layer_actions_restored");
        check(m_plater->new_project(true, true) != wxID_CANCEL, "pause_versions_release_project");
        store.remove_materialization(restored);
    }

    void verify_attachment_retention()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "attachment_versions_new_project");
        const auto root = std::filesystem::path(data_dir()) / "version-test";
        ProjectVersionStore store(root, "p-attachments");
        const auto blob = root / "p-attachments" / "attachments" / "a-1" / "note.txt";
        std::filesystem::create_directories(blob.parent_path());
        {
            std::ofstream out(blob, std::ios::binary);
            out << "note";
        }
        const auto capture = [this, &store](const std::string& state, std::uint64_t revision) {
            const std::string id = ProjectVersionStore::new_id();
            const auto metadata = store.pending_metadata_path(id);
            check(m_plater->export_3mf(fs::path(metadata.string()), SaveStrategy::Backup | SaveStrategy::Silence) >= 0,
                  "attachment_versions_metadata_captured");
            store.publish(store.freeze(m_plater->model(), id, revision, state, "", "attachment-test"));
        };
        capture("{\"project\":{\"projectId\":\"p-attachments\"},\"attachments\":[{\"id\":\"a-1\",\"storedName\":\"note.txt\",\"sizeBytes\":4}]}", 1);
        check(std::filesystem::is_regular_file(blob), "attachment_versions_blob_committed");
        capture("{\"project\":{\"projectId\":\"p-attachments\"},\"attachments\":[]}", 2);
        store.prune(1, 1024 * 1024);
        check(store.history().size() == 1 && !std::filesystem::exists(blob),
              "attachment_versions_unreferenced_blob_pruned");
    }

    void verify_legacy_delete_history()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "legacy_delete_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        const std::vector<size_t> loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{cube}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(loaded.size() == 1, "legacy_delete_cube_loaded");
        check(m_plater->select_object(0), "legacy_delete_object_selected");
        m_app.obj_list()->remove();
        check(m_plater->model().objects.empty(), "legacy_delete_removes_object");

        const char* newest = nullptr;
        const char* previous = nullptr;
        check(m_plater->undo_redo_string_getter(true, 0, &newest) &&
                  std::string(newest).find("Delete Object") == 0,
              "legacy_delete_keeps_object_snapshot");
        check(m_plater->undo_redo_string_getter(true, 1, &previous) && std::string(previous) == "Delete selected",
              "legacy_delete_keeps_selection_snapshot");
    }

    // The snapshot names each plate's type as plate_layout takes it: a plate
    // with no choice of its own reports the project's.
    // A model opened into an empty project, as a person opens or drops a file,
    // is how the project was made; the change log starts after it. A model
    // dropped onto a project that already has one is an edit.
    void verify_first_model_is_not_an_edit()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "first_model_new_project");
        OrcaWorkspaceAdapter workspace(*m_plater);
        std::vector<WorkspaceEdit> edits;
        const auto subscription = workspace.subscribe_edits([&edits](const WorkspaceEdit& edit) { edits.push_back(edit); });
        const auto steps = [&edits](const std::string& prefix) {
            return std::count_if(edits.begin(), edits.end(), [&prefix](const WorkspaceEdit& edit) {
                return edit.kind == EditKind::Step && edit.label.rfind(prefix, 0) == 0;
            });
        };
        wxArrayString cube;
        cube.Add(wxString::FromUTF8(std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl"));
        check(m_plater->load_files(cube) && m_plater->model().objects.size() == 1, "first_model_opened");
        check(steps("") == 0, "first_model_is_not_an_edit");
        check(m_plater->select_object(0), "first_model_selected");
        m_plater->mirror(Slic3r::X);
        check(steps("Mirror") == 1, "edit_after_first_model_is_logged");
        // A file with an accent in its name. On Windows OrcaSlicer names the
        // undo step in the system's code page, which JSON cannot hold: every
        // later save of the project failed (Sentry JUSPRIN-APP-3G).
        const std::string           accented = "Amor_de_m\xC3\xA3" "e_3D.stl";
        const std::filesystem::path dropped  = std::filesystem::u8path(data_dir()) / std::filesystem::u8path(accented);
        std::filesystem::copy_file(std::filesystem::u8path(std::string(cube[0].ToUTF8())), dropped,
                                   std::filesystem::copy_options::overwrite_existing);
        wxArrayString second;
        second.Add(wxString::FromUTF8(dropped.u8string()));
        // As the canvas's drop target adds it; any other opened file starts a
        // new project.
        auto* shell = Slic3r::GUI::JusPrin::installed_shell();
        check(shell != nullptr && shell->add_dropped_files(second) && m_plater->model().objects.size() == 2, "second_model_dropped");
        check(steps("Load File: " + accented) == 1, "model_added_to_a_project_is_an_edit");
        check(shell != nullptr && shell->autosave()->save_now(), "project_with_an_accented_file_saved");
    }

    // OrcaSlicer's new project gives the model its new temporary folder before
    // it returns. The project change reaches listeners only after that, so
    // the folder they read is the one the project keeps: the chat document
    // tells a new project from the old one by that folder.
    void verify_project_replaced_after_its_folder()
    {
        OrcaWorkspaceAdapter workspace(*m_plater);
        std::vector<std::string> folders_seen;
        const auto subscription = workspace.subscribe([&](const WorkspaceChanged& change) {
            if (has_reason(change.reasons, WorkspaceChangeReasons::Project))
                folders_seen.push_back(workspace.auxiliary_data_dir());
        });
        check(m_plater->new_project(true, true) != wxID_CANCEL, "project_replaced_new_project");
        const std::string kept = workspace.auxiliary_data_dir();
        check(!folders_seen.empty(), "project_replaced_reaches_listeners");
        check(std::all_of(folders_seen.begin(), folders_seen.end(), [&kept](const std::string& seen) { return seen == kept; }),
              "project_replaced_after_its_folder");
    }

    // A file opened as a new project releases the open one, which discards
    // the unsaved preset values it had (a 3MF's embedded process is loaded as
    // such). They belonged to the project that closed: none is an edit in the
    // new one.
    void verify_released_preset_values_are_not_edits()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "release_values_new_project");
        OrcaWorkspaceAdapter workspace(*m_plater);
        std::vector<WorkspaceEdit> edits;
        const auto subscription = workspace.subscribe_edits([&edits](const WorkspaceEdit& edit) { edits.push_back(edit); });
        const auto wall_edits = [&edits] {
            return std::count_if(edits.begin(), edits.end(), [](const WorkspaceEdit& edit) {
                return edit.kind == EditKind::Setting && edit.key == "wall_loops";
            });
        };
        auto* tab = m_app.get_tab(Preset::TYPE_PRINT);
        auto& prints = m_app.preset_bundle->prints;
        DynamicPrintConfig unsaved;
        unsaved.set_deserialize_strict("wall_loops", prints.get_edited_preset().config.opt_int("wall_loops") == 5 ? "6" : "5");
        tab->load_config(unsaved);
        check(prints.current_is_dirty() && wall_edits() == 1, "release_values_unsaved_value_set");
        edits.clear();
        check(workspace.release_project("Released"), "release_values_project_released");
        check(!prints.current_is_dirty(), "release_values_unsaved_value_dropped");
        check(std::none_of(edits.begin(), edits.end(), [](const WorkspaceEdit& edit) { return edit.kind == EditKind::Setting; }),
              "released_preset_values_are_not_edits");
        tab->load_config(unsaved);
        check(wall_edits() == 1, "edit_after_release_is_logged");
        prints.discard_current_changes();
        tab->load_current_preset();
    }

    // JusPrin turns OrcaSlicer's Remember printer configuration off at
    // startup (ShellController), so a printer switch keeps the project's
    // filaments. With it on, a printer never used before brings back one
    // filament, and OrcaSlicer erases the colour painting and part filaments
    // above it. The switch here goes to such a printer with the preference
    // written under the key JusPrin writes, so it fails if OrcaSlicer stops
    // reading that key while still bringing back the remembered list.
    void verify_printer_switch_keeps_project_filaments()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "keep_filaments_new_project");
        AppConfig&        config   = *m_app.app_config;
        const bool        remember = config.get_bool("remember_printer_config");
        PresetBundle&     bundle   = *m_app.preset_bundle;
        PresetCollection& printers = bundle.printers;
        Tab*              tab      = m_app.get_tab(Preset::TYPE_PRINTER);
        const std::string original = printers.get_selected_preset_name();
        const std::size_t slots    = bundle.filament_presets.size();
        const std::string other    = "Harness Switch Printer";
        printers.save_current_preset(other);
        check(tab->select_preset(original) && printers.get_selected_preset_name() == original, "keep_filaments_second_printer_made");
        config.clear_printer_settings(other);
        config.set_bool("remember_printer_config", false);

        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        check(m_plater->load_files(std::vector<boost::filesystem::path>{cube},
              LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false).size() == 1,
              "keep_filaments_cube_loaded");
        while (bundle.filament_presets.size() < 3)
            m_plater->sidebar().add_filament();
        check(bundle.filament_presets.size() == 3, "keep_filaments_three_filaments");

        ModelVolume&     volume = *m_plater->model().objects[0]->volumes[0];
        TriangleSelector selector(volume.mesh());
        selector.set_facet(0, EnforcerBlockerType(3));
        check(volume.mmu_segmentation_facets.set(selector), "keep_filaments_painted_with_filament_3");
        const std::string painted = volume.mmu_segmentation_facets.get_triangle_as_string(0);

        OrcaWorkspaceAdapter workspace(*m_plater);
        PrinterSetupRequest  to_other, back;
        to_other.printer_preset = other;
        back.printer_preset     = original;
        PrinterSetupPreview applied;
        const auto preview = workspace.preview_printer_setup(to_other);
        check(preview.valid && preview.resulting.filaments.size() == 3, "printer_switch_preview_keeps_project_filaments");
        check(workspace.apply_printer_setup(to_other, applied).succeeded() && printers.get_selected_preset_name() == other &&
                  bundle.filament_presets.size() == 3,
              "printer_switch_keeps_project_filaments");
        m_plater->canvas3D()->reload_scene(true, true);
        check(m_plater->model().objects[0]->volumes[0]->mmu_segmentation_facets.get_triangle_as_string(0) == painted,
              "printer_switch_keeps_painting");

        check(workspace.apply_printer_setup(back, applied).succeeded() && m_plater->new_project(true, true) != wxID_CANCEL,
              "keep_filaments_first_printer_reselected");
        while (bundle.filament_presets.size() > slots)
            m_plater->sidebar().delete_filament(bundle.filament_presets.size() - 1, 0);
        config.clear_printer_settings(other);
        config.set_bool("remember_printer_config", remember);
        check(printers.delete_preset(other) && bundle.filament_presets.size() == slots &&
                  printers.get_selected_preset_name() == original,
              "keep_filaments_fixture_restored");
    }

    void verify_plate_type()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "plate_type_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        const std::vector<size_t> loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{cube}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(loaded.size() == 1, "plate_type_cube_loaded");
        check(m_plater->get_partplate_list().create_plate(true) == 1, "plate_type_second_plate_created");
        m_plater->select_plate(0);

        OrcaWorkspaceAdapter workspace(*m_plater);
        const WorkspaceSnapshot before = workspace.snapshot();
        const std::string project_type = workspace.configured_printer().plate_type;
        check(!project_type.empty() && before.plates.size() == 2 && before.plates[0].bed_type == project_type &&
                  before.plates[1].bed_type == project_type,
              "plate_type_follows_project");
        const std::string other = project_type == "Textured PEI Plate" ? "Smooth Cool Plate" : "Textured PEI Plate";
        LayoutRequest request;
        LayoutPlate row;
        row.id       = before.plates[1].id;
        row.bed_type = ascii_lower(other);
        request.plates.push_back(row);
        LayoutResult result;
        check(workspace.lay_out(request, "plate-type", result).succeeded(), "plate_type_layout_succeeds");
        const WorkspaceSnapshot after = workspace.snapshot();
        check(after.plates[1].bed_type == other, "plate_type_reads_layout_choice_in_orca_words");
        check(after.plates[0].bed_type == project_type, "plate_type_other_plate_unchanged");
    }

    // OrcaSlicer gives a choice of plate only for a Bambu Lab printer or one
    // whose profile turns on support_multi_bed_types. For any other printer it
    // selects the printer's one plate again each time its sidebar follows the
    // printer, so a plate the AI or the printer menu had chosen went back by
    // itself, and the bed temperature with it.
    void verify_printer_with_one_plate()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "one_plate_new_project");
        AppConfig&        config   = *m_app.app_config;
        PresetCollection& printers = m_app.preset_bundle->printers;
        Tab*              tab      = m_app.get_tab(Preset::TYPE_PRINTER);
        const std::string original = printers.get_selected_preset_name();
        const std::string one      = "Harness One Plate Printer";
        OrcaWorkspaceAdapter workspace(*m_plater);
        const std::string original_plate = workspace.configured_printer().plate_type;

        printers.save_current_preset(one);
        Preset* preset = printers.find_preset(one, false);
        check(preset != nullptr && tab->select_preset(original), "one_plate_printer_made");
        preset = printers.find_preset(one, false);
        preset->config.set_key_value("printer_model", new ConfigOptionString("Harness One Plate Model"));
        preset->config.set_key_value("support_multi_bed_types", new ConfigOptionBool(false));
        preset->config.set_key_value("default_bed_type", new ConfigOptionString(""));

        const std::string only  = "Smooth High Temp Plate";
        const std::string other = "Textured PEI Plate";
        PrinterSetupRequest pick_first;
        pick_first.plate_type = other;
        PrinterSetupPreview applied;
        check(workspace.apply_printer_setup(pick_first, applied).succeeded() && workspace.configured_printer().plate_type == other,
              "one_plate_first_printer_takes_a_plate");
        PrinterSetupRequest to_one;
        to_one.printer_preset = one;
        const PrinterSetupPreview switching = workspace.preview_printer_setup(to_one);
        check(switching.valid && std::any_of(switching.substitutions.begin(), switching.substitutions.end(),
                                             [&](const SetupSubstitution& item) { return item.kind == "plate" && item.from == other; }),
              "one_plate_preview_says_the_switch_replaces_the_plate");
        check(workspace.apply_printer_setup(to_one, applied).succeeded() && applied.resulting.plate_type == only, "one_plate_printer_selected");

        check(SetupCommands::bed_types().empty(), "one_plate_menu_offers_no_choice");
        PrinterSetupRequest pick;
        pick.plate_type = other;
        const PrinterSetupPreview preview = workspace.preview_printer_setup(pick);
        check(!preview.valid && preview.issues.size() == 1 && preview.issues.front().code == "unsupported_plate" &&
                  preview.issues.front().message.find(only) != std::string::npos &&
                  preview.issues.front().message.find("hot_plate_temp_initial_layer") != std::string::npos,
              "one_plate_preview_refuses_another_plate");
        const bool        accepted = workspace.apply_printer_setup(pick, applied).succeeded();
        const std::string before   = workspace.configured_printer().plate_type;
        m_plater->sidebar().update_presets(Preset::TYPE_PRINTER);
        const std::string after = workspace.configured_printer().plate_type;
        std::cout << "HARNESS NOTE one plate printer: set " << (accepted ? "accepted" : "refused") << ", plate " << before
                  << ", after the sidebar follows the printer " << after << std::endl;
        check(before == after, "one_plate_choice_does_not_go_back_by_itself");
        check(!accepted && after == only, "one_plate_setup_refuses_another_plate");
        pick.plate_type = only;
        check(workspace.preview_printer_setup(pick).valid, "one_plate_its_own_plate_is_valid");

        LayoutRequest layout;
        LayoutPlate   row;
        row.id       = workspace.snapshot().plates[0].id;
        row.bed_type = other;
        layout.plates.push_back(row);
        LayoutResult laid_out;
        check(workspace.lay_out(layout, "one-plate", laid_out).error == WorkspaceError::InvalidArgument &&
                  workspace.snapshot().plates[0].bed_type == only,
              "one_plate_layout_refuses_another_plate");

        PrinterSetupRequest back;
        back.printer_preset = original;
        check(workspace.apply_printer_setup(back, applied).succeeded(), "one_plate_first_printer_reselected");
        PrinterSetupRequest restore;
        restore.plate_type = original_plate;
        check(workspace.apply_printer_setup(restore, applied).succeeded(), "one_plate_first_plate_restored");
        config.clear_printer_settings(one);
        check(printers.delete_preset(one) && printers.get_selected_preset_name() == original, "one_plate_fixture_restored");
    }

    // A layout OrcaSlicer would refuse part-way is refused before any row is
    // applied: both cases once failed after renaming, adding and disabling.
    void verify_layout_checks_before_changing()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "layout_checks_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        for (int copy = 0; copy < 2; ++copy)
            m_plater->load_files(std::vector<boost::filesystem::path>{cube},
                                 LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(m_plater->model().objects.size() == 2, "layout_checks_two_cubes_loaded");
        OrcaWorkspaceAdapter workspace(*m_plater);
        const ObjectId first(workspace.snapshot().session, m_plater->model().objects[0]->id().id);
        const ObjectId second(workspace.snapshot().session, m_plater->model().objects[1]->id().id);
        const auto plate_count = [this] { return m_plater->get_partplate_list().get_plate_count(); };
        const auto name_of = [this](std::size_t index) { return m_plater->model().objects[index]->name; };
        const auto prints = [this](std::size_t index) { return m_plater->model().objects[index]->instances.front()->printable; };
        const std::string first_name = name_of(0);

        // A row that disables an object and asks for copies of it.
        LayoutRequest disabling;
        disabling.objects.push_back({first, std::nullopt, std::nullopt, std::nullopt, std::string("Renamed by a refused call"), std::nullopt});
        disabling.objects.push_back({second, false, 3, std::nullopt, std::nullopt, std::nullopt});
        disabling.plates.push_back({std::nullopt, std::string("Added by a refused call"), std::nullopt});
        const int plates_before = plate_count();
        LayoutResult result;
        const CommandResult refused = workspace.lay_out(disabling, "layout-checks-1", result);
        check(refused.error == WorkspaceError::Refused, "layout_copies_of_a_disabled_object_are_refused");
        check(refused.message.find("disabled by this same row") != std::string::npos, "layout_refusal_names_the_row_that_disables");
        check(plate_count() == plates_before, "layout_refused_adds_no_plate");
        check(name_of(0) == first_name, "layout_refused_renames_nothing");
        check(prints(1) && m_plater->model().objects[1]->instances.size() == 1, "layout_refused_leaves_the_object_enabled");

        // An object already disabled is copied only when the same row enables it.
        LayoutRequest disable;
        disable.objects.push_back({second, false, std::nullopt, std::nullopt, std::nullopt, std::nullopt});
        check(workspace.lay_out(disable, "layout-checks-2", result).succeeded() && !prints(1), "layout_disables_an_object");
        LayoutRequest copies;
        copies.objects.push_back({second, std::nullopt, 2, std::nullopt, std::nullopt, std::nullopt});
        const CommandResult still_disabled = workspace.lay_out(copies, "layout-checks-3", result);
        check(still_disabled.error == WorkspaceError::Refused &&
                  still_disabled.message.find("Pass enabled: true") != std::string::npos,
              "layout_copies_of_a_disabled_object_say_how_to_enable_it");
        copies.objects.front().enabled = true;
        check(workspace.lay_out(copies, "layout-checks-4", result).succeeded() &&
                  m_plater->model().objects[1]->instances.size() == 2 && prints(1),
              "layout_enabling_in_the_same_row_copies");

        // More new plates than the project has room for.
        while (plate_count() < int(PartPlateList::MAX_PLATES_COUNT) - 1)
            m_plater->get_partplate_list().create_plate(false);
        LayoutRequest crowded;
        crowded.objects.push_back({first, std::nullopt, std::nullopt, std::nullopt, std::string("Renamed by a crowded call"), std::nullopt});
        crowded.plates.push_back({std::nullopt, std::string("Room for this one"), std::nullopt});
        crowded.plates.push_back({std::nullopt, std::string("Not for this one"), std::nullopt});
        const int before_crowded = plate_count();
        const CommandResult full = workspace.lay_out(crowded, "layout-checks-5", result);
        check(full.error == WorkspaceError::Refused, "layout_past_the_plate_limit_is_refused");
        check(full.message.find("it can take 1 more") != std::string::npos, "layout_plate_limit_says_how_many_fit");
        check(plate_count() == before_crowded && name_of(0) == first_name, "layout_past_the_plate_limit_changes_nothing");
        crowded.plates.pop_back();
        check(workspace.lay_out(crowded, "layout-checks-6", result).succeeded() &&
                  plate_count() == int(PartPlateList::MAX_PLATES_COUNT),
              "layout_up_to_the_plate_limit_succeeds");
    }

    // plate_layout's enabled switches every copy; the objects section has to
    // show it, or a model cannot tell why copies of the object are refused.
    void verify_layout_enabled_in_details()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "layout_enabled_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        const std::vector<size_t> loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{cube}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(loaded.size() == 1, "layout_enabled_cube_loaded");

        OrcaWorkspaceAdapter workspace(*m_plater);
        const ObjectDetails before = workspace.object_details().front();
        check(before.printable, "layout_enabled_object_starts_printable");
        LayoutRequest request;
        LayoutObject  row;
        row.id      = before.id;
        row.enabled = false;
        request.objects.push_back(row);
        LayoutResult result;
        check(workspace.lay_out(request, "layout-disable", result).succeeded(), "layout_enabled_disable_succeeds");
        const ObjectDetails disabled = workspace.object_details().front();
        check(!disabled.printable && disabled.printable_instances == 0, "layout_enabled_disable_shows_in_details");

        row.enabled  = true;
        row.quantity = 2;
        request.objects = {row};
        check(workspace.lay_out(request, "layout-enable", result).succeeded(), "layout_enabled_enable_succeeds");
        const ObjectDetails enabled = workspace.object_details().front();
        check(enabled.printable && enabled.instances == 2 && enabled.printable_instances == 2,
              "layout_enabled_enable_shows_in_details");
        // One copy switched off in the object list is not the whole object.
        ModelObject& object = *m_plater->model().objects.front();
        object.instances.front()->printable = false;
        const ObjectDetails partly = workspace.object_details().front();
        check(!partly.printable && partly.printable_instances == 1, "layout_enabled_one_copy_off_is_counted");
        object.instances.front()->printable = true;
        object.printable = false;
        const ObjectDetails switched_off = workspace.object_details().front();
        check(!switched_off.printable && switched_off.printable_instances == 0, "layout_enabled_object_switch_counts");
        object.printable = true;
    }

    void verify_disabled_gizmo_wheel()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "gizmo_wheel_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        const std::vector<size_t> loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{cube}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(loaded.size() == 1, "gizmo_wheel_cube_loaded");
        check(m_plater->select_object(0), "gizmo_wheel_object_selected");

        GLGizmosManager& gizmos = m_plater->canvas3D()->get_gizmos_manager();
        check(gizmos.open_gizmo(GLGizmosManager::FdmSupports), "gizmo_wheel_painter_activated");
        wxMouseEvent wheel(wxEVT_MOUSEWHEEL);
        wheel.m_wheelRotation = wheel.m_wheelDelta = 120;
        wheel.SetControlDown(true);
        wheel.SetRawControlDown(true);
        gizmos.set_picker_input_enabled(false);
        check(gizmos.on_mouse_wheel(wheel), "gizmo_wheel_dispatches_when_picker_input_disabled");
        gizmos.set_active_gizmo_input_enabled(false);
        check(!gizmos.on_mouse_wheel(wheel), "gizmo_wheel_respects_active_input_gate");
        gizmos.set_active_gizmo_input_enabled(true);
        gizmos.set_picker_input_enabled(true);
        m_plater->canvas3D()->reset_all_gizmos();
    }

    void setup_manual_canvas()
    {
        m_plater = m_app.plater();
        if (m_plater == nullptr) {
            fail("Plater was not constructed");
            return;
        }

        m_plater->new_project(true, true);
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        m_plater->load_files(std::vector<boost::filesystem::path>{cube},
                             LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        ModelObject* object = m_plater->model().objects.front();
        object->center_around_origin();
        object->instances.front()->set_offset(Vec3d(128.0, 128.0, -object->origin_translation(2)));
        m_plater->update();

        if (m_state->mode == HarnessState::Mode::ManualJusPrin) {
            m_manual_controller = std::make_unique<CanvasPresentationController>(*m_plater->canvas3D());
            m_manual_controller->toggle_tool(GLGizmosManager::Move);
        }
        if (m_app.mainframe != nullptr) {
            m_app.mainframe->Bind(wxEVT_CLOSE_WINDOW, [weak = weak_from_this()](wxCloseEvent& event) {
                if (const auto self = weak.lock(); self && self->m_manual_controller)
                    self->m_manual_controller->detach();
                event.Skip();
            });
            m_app.mainframe->Maximize();
        }
        auto* ready_timer = new wxTimer();
        ready_timer->Bind(wxEVT_TIMER, [self = shared_from_this(), ready_timer](wxTimerEvent&) {
            ready_timer->Stop();
            if (self->m_app.mainframe != nullptr)
                self->m_app.mainframe->select_tab(TAB_ID_PREPARE);
            self->m_plater->canvas3D()->reload_scene(true, true);
            self->m_plater->select_object(0);
            std::cerr << "HARNESS MANUAL READY "
                      << (self->m_state->mode == HarnessState::Mode::ManualJusPrin ? "jusprin" : "stock") << '\n';
            delete ready_timer;
        });
        ready_timer->StartOnce(500);
        m_state->result = 0;
    }

    void verify_committed_transform()
    {
        try {
            check(transform_event_count() == m_transform_events_before + 1, "committed_move_observed_once");
            // The move reaches the adapter through the queued
            // EVT_GLCANVAS_INSTANCE_MOVED, interleaved with queued
            // EVT_GLCANVAS_OBJECT_SELECT events that each publish a
            // Selection-only change, so the move need not be the last change
            // (on Windows two follow it). Skip those.
            const auto last = std::find_if(m_changes.rbegin(), m_changes.rend(), [](const WorkspaceChanged& change) {
                return change.reasons != WorkspaceChangeReasons::Selection;
            });
            check(last != m_changes.rend() && has_reason(last->reasons, WorkspaceChangeReasons::Transform),
                  "committed_move_has_transform_reason");

            GLCanvas3D& canvas = *m_plater->canvas3D();
            const bool stock_hidden = canvas.legacy_overlays_hidden();
            CanvasPresentationController controller(canvas);
            check(canvas.legacy_overlays_hidden(), "policy_hides_legacy_overlays");
            check(!canvas.get_gizmos_manager().is_picker_input_enabled(),
                  "policy_hides_gizmo_picker_input");
            check(canvas.get_gizmos_manager().is_active_gizmo_input_enabled(),
                  "policy_keeps_active_gizmo_input");
            // The tool strip's buttons toggle: a click opens the tool, a
            // click on another switches to it, and a second click closes it.
            const auto open_tool = [&canvas]() { return canvas.get_gizmos_manager().get_current_type(); };
            check(controller.toggle_tool(GLGizmosManager::Move), "controller_opens_move");
            check(open_tool() == GLGizmosManager::Move, "move_is_open");
            check(controller.toggle_tool(GLGizmosManager::Rotate), "controller_switches_to_rotate");
            check(open_tool() == GLGizmosManager::Rotate, "rotate_replaces_move");
            check(controller.toggle_tool(GLGizmosManager::Rotate), "controller_closes_rotate");
            check(open_tool() == GLGizmosManager::Undefined, "second_click_closes_rotate");
            check(controller.toggle_tool(GLGizmosManager::Scale), "controller_opens_scale");
            check(open_tool() == GLGizmosManager::Scale, "scale_is_open");
            check(controller.toggle_tool(GLGizmosManager::Scale), "controller_closes_scale");
            check(open_tool() == GLGizmosManager::Undefined, "second_click_closes_scale");
            controller.detach();
            check(canvas.legacy_overlays_hidden() == stock_hidden, "controller_restores_stock_overlays");

            const ProjectSessionId old_session = m_workspace->snapshot().session;
            const ObjectId old_id = m_first;
            check(m_plater->new_project(true, true) != wxID_CANCEL, "project_replacement");
            check(m_workspace->snapshot().session != old_session, "project_replacement_changes_session");
            check(m_workspace->select_object(old_id).error == WorkspaceError::StaleId, "prior_session_id_is_stale");
            const std::size_t before_unavailable = m_changes.size();
            check(m_workspace->undo().error == WorkspaceError::Refused, "unavailable_undo_reports_failure");
            check(m_changes.size() == before_unavailable, "unavailable_undo_emits_no_event");

            auto teardown_workspace = std::make_shared<std::unique_ptr<OrcaWorkspaceAdapter>>(
                std::make_unique<OrcaWorkspaceAdapter>(*m_plater));
            check((*teardown_workspace)->select_object(old_id).error == WorkspaceError::StaleId,
                  "recreated_adapter_preserves_project_session");
            auto teardown_subscription = std::make_shared<WorkspaceSubscription>();
            bool teardown_called = false;
            *teardown_subscription = (*teardown_workspace)->subscribe(
                [teardown_workspace, teardown_subscription, &teardown_called](const WorkspaceChanged&) {
                    teardown_called = true;
                    teardown_subscription->reset();
                    teardown_workspace->reset();
                });
            m_plater->get_partplate_list().create_plate(true);
            check(teardown_called && !*teardown_workspace, "adapter_teardown_during_native_dispatch_is_safe");

            verify_managed_mesh_versions();
        } catch (const std::exception& error) {
            fail(std::string("transform verification exception: ") + error.what());
        } catch (...) {
            fail("unknown transform verification exception");
        }
    }

    // Managed projects retain changed meshes in the version store. Region
    // paint and repair must advance that resource without Orca's backup cache.
    void verify_managed_mesh_versions()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "managed_mesh_new_project");
        const fs::path open_cube = fs::path(data_dir()) / "open-cube.stl";
        {
            std::ifstream in(std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl", std::ios::binary);
            std::stringstream stl;
            stl << in.rdbuf();
            std::string text = stl.str();
            const std::size_t first = text.find("  facet");
            const std::size_t last = text.find('\n', text.find("endfacet", first));
            text.erase(first, last + 1 - first);
            std::ofstream(open_cube.string(), std::ios::binary) << text;
        }
        const auto loaded = m_plater->load_files(
            std::vector<boost::filesystem::path>{open_cube.string()}, LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false);
        check(loaded.size() == 1, "managed_mesh_open_cube_loaded");
        auto* shell = Slic3r::GUI::JusPrin::installed_shell();
        auto* autosave = shell ? shell->autosave() : nullptr;
        check(autosave != nullptr, "managed_mesh_autosave_available");
        if (loaded.size() != 1 || autosave == nullptr) {
            finish();
            return;
        }
        Model& model = m_plater->model();
        ModelObject& object = *model.objects.front();
        const fs::path backup_file = model.get_backup_path() + "/3D/Objects/" + object.name + "_" +
                                     std::to_string(model.get_object_backup_id(object)) + ".model";
        auto saved_resource = [this, autosave](const std::string& label) {
            check(autosave->save_now(), label + "_saved");
            const auto versions = autosave->history();
            check(!versions.empty() && !versions.back().objects.empty(), label + "_version_has_mesh");
            return versions.empty() || versions.back().objects.empty() ? std::string() :
                versions.back().objects.front().resource.id;
        };
        std::string resource = saved_resource("managed_mesh_loaded");
        const std::string initial_version = autosave->current_version();
        const std::string initial_layer_height = m_app.preset_bundle->prints.get_edited_preset().config.opt_serialize("layer_height");
        bool found_metadata = false;
        const auto saved_projects = read_saved_projects(*autosave).value();
        for (const auto& project : saved_projects) {
            const auto metadata = std::filesystem::u8path(project.store_path) / "versions" /
                                  autosave->current_version() / "metadata.3mf";
            if (!std::filesystem::is_regular_file(metadata))
                continue;
            found_metadata = true;
            mz_zip_archive archive;
            mz_zip_zero_struct(&archive);
            check(open_zip_reader(&archive, metadata.u8string()), "managed_mesh_metadata_opens");
            size_t size = 0;
            void* data = mz_zip_reader_extract_file_to_heap(&archive, "Metadata/project_settings.config", &size, 0);
            check(data != nullptr, "managed_mesh_project_settings_present");
            if (data != nullptr) {
                const auto config = nlohmann::json::parse(std::string(static_cast<const char*>(data), size));
                mz_free(data);
                std::set<std::string> saved_keys;
                for (auto it = config.begin(); it != config.end(); ++it)
                    if (it.key() != "version" && it.key() != "name" && it.key() != "from" &&
                        it.key() != "different_settings_to_system")
                        saved_keys.insert(it.key());
                const auto& groups = config.at("different_settings_to_system");
                check(groups.size() == config.at("filament_colour").size() + 2,
                      "managed_mesh_different_settings_group_count");
                for (std::size_t index = 0; index < groups.size(); ++index) {
                    std::vector<std::string> keys;
                    check(unescape_strings_cstyle(groups[index].get<std::string>(), keys),
                          "managed_mesh_different_settings_decode_" + std::to_string(index));
                    const std::set<std::string> protected_keys(keys.begin(), keys.end());
                    for (const std::string& key : saved_keys)
                        if (protected_keys.find(key) == protected_keys.end()) {
                            std::cerr << "HARNESS MISSING PROTECTED KEY " << index << ' ' << key << '\n';
                            break;
                        }
                    check(std::includes(protected_keys.begin(), protected_keys.end(),
                                        saved_keys.begin(), saved_keys.end()),
                          "managed_mesh_all_settings_protected_" + std::to_string(index));
                }
            }
            close_zip_reader(&archive);
            break;
        }
        check(found_metadata, "managed_mesh_metadata_found");
        RegionRecord region;
        region.id = "r1";
        region.kind = "support";
        region.session = m_workspace->snapshot().session.value();
        region.object = object.id().id;
        region.object_name = object.name;
        region.part_facets = {object.volumes.front()->mesh().facets_count()};
        region.artifacts.push_back({"paint", "support", "enforcer", {}, 0, {1, 2, 3}});
        std::vector<RegionRecord> applied;
        check(m_workspace->apply_regions({region}, {}, applied).succeeded(), "managed_mesh_region_paint_succeeds");
        std::string next = saved_resource("managed_mesh_region_paint");
        check(!next.empty() && next != resource, "managed_mesh_region_paint_changes_resource");
        resource = next;
        check(m_workspace->remove_regions({region}).succeeded(), "managed_mesh_region_removal_succeeds");
        next = saved_resource("managed_mesh_region_removal");
        check(!next.empty() && next != resource, "managed_mesh_region_removal_changes_resource");
        resource = next;
        RepairResult repaired;
        const ObjectId id = m_workspace->snapshot().plates.front().objects.front().id;
        check(m_workspace->repair_object(id, repaired).succeeded() && repaired.changed,
              "managed_mesh_repair_succeeds");
        next = saved_resource("managed_mesh_repair");
        check(!next.empty() && next != resource, "managed_mesh_repair_changes_resource");
        check(!fs::exists(backup_file), "managed_mesh_skips_orca_backup_cache");
        check(autosave->restore(initial_version), "managed_mesh_restores_protected_checkpoint");
        check(m_plater->model().objects.size() == 1, "managed_mesh_restores_original_object");
        check(m_app.preset_bundle->prints.get_edited_preset().config.opt_serialize("layer_height") == initial_layer_height,
              "managed_mesh_restores_layer_height");
        m_plater->sidebar().add_filament();
        check(m_app.preset_bundle->filament_presets.size() == 2, "managed_mesh_second_filament_added");
        check(autosave->save_now(), "managed_mesh_two_filament_checkpoint_saved");
        const std::string two_filament_version = autosave->current_version();
        m_plater->sidebar().delete_filament(1, 0);
        check(m_app.preset_bundle->filament_presets.size() == 1, "managed_mesh_second_filament_removed");
        check(autosave->save_now(), "managed_mesh_one_filament_checkpoint_saved");
        // A checkpoint marks every setting as the project's own, which Orca's
        // 3MF safety check would read as modified G-code. Restoring one must
        // not show that warning or any other dialog.
        ShownDialogs restore_dialogs;
        restore_dialogs.Register();
        const bool restored_two_filaments = autosave->restore(two_filament_version);
        restore_dialogs.Unregister();
        check(restored_two_filaments, "managed_mesh_two_filament_checkpoint_restored");
        check(m_app.preset_bundle->filament_presets.size() == 2, "managed_mesh_two_filament_slots_restored");
        check(restore_dialogs.titles.empty(), "managed_mesh_checkpoint_restore_shows_no_dialog");
        restore_dialogs.print("CHECKPOINT_RESTORE_DIALOGS");
        verify_unknown_preset_checkpoint(*autosave);
        verify_released_project_store(*autosave);
        verify_double_click_opens_once(*autosave);
        verify_object_name_with_file_name_characters(*autosave);
        verify_project_saved_with_raw_object_file_name(*autosave);
        verify_slice_failure();
    }

    // OrcaSlicer's Text tool names a part after its text, and "Split to
    // Objects" names each new object after its part, so an object's name can
    // hold characters a file name cannot. OrcaSlicer's 3MF writer puts the
    // name into the path of the object's own file, which the version store
    // unpacks to disk. The project still saves, restores with the exact name,
    // and exports. The name is "Exaltação: 24/11/2026" in UTF-8 plus the rest
    // of the characters OrcaSlicer's own rename refuses.
    void verify_object_name_with_file_name_characters(ProjectAutosave& autosave)
    {
        const std::string name = "Exalta\xC3\xA7\xC3\xA3o: 24/11/2026  <a>\\b|c?d*\"e\"";
        check(m_plater->new_project(true, true) != wxID_CANCEL, "object_name_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        check(m_plater->load_files(std::vector<boost::filesystem::path>{cube},
              LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false).size() == 1,
              "object_name_cube_loaded");
        // Saved under the file's name first, so the renamed version reuses a
        // stored object file that was written under another name.
        check(autosave.save_now(), "object_name_plain_saved");
        m_plater->model().objects.front()->name = name;
        check(autosave.save_now(), "object_name_with_file_name_characters_saved");
        const std::string named_version = autosave.current_version();
        m_plater->model().objects.front()->name = "plain";
        check(autosave.save_now(), "object_name_renamed_back_saved");
        check(autosave.restore(named_version), "object_name_version_restored");
        check(m_plater->model().objects.size() == 1, "object_name_restored_one_object");
        check(!m_plater->model().objects.empty() && m_plater->model().objects.front()->name == name,
              "object_name_restored_exactly");

        const std::filesystem::path exported = std::filesystem::path(data_dir()) / "object-name-export.3mf";
        check(autosave.export_copy(exported), "object_name_project_exported");
        check(m_plater->new_project(true, true) != wxID_CANCEL, "object_name_export_new_project");
        ShownDialogs dialogs;
        dialogs.Register();
        const auto loaded = m_plater->load_files(std::vector<boost::filesystem::path>{exported.string()},
                                                 LoadStrategy::LoadModel | LoadStrategy::LoadConfig, false);
        dialogs.Unregister();
        dialogs.print("OBJECT_NAME_EXPORT_DIALOGS");
        check(!loaded.empty() && m_plater->model().objects.size() == 1, "object_name_export_opened");
        check(!m_plater->model().objects.empty() && m_plater->model().objects.front()->name == name,
              "object_name_export_keeps_name");
    }

    // tests/data/jusprin_project_store_raw_object_name holds a project saved
    // before the writer cleaned the object's file name: its files keep the
    // raw name ("3D/Objects/Exaltação: 24.11.2026_1.model"). Only macOS and
    // Linux could save one, since Windows refuses the colon. It opens with
    // its name, and a later version, which reuses the object's stored file
    // under the cleaned name, restores.
    void verify_project_saved_with_raw_object_file_name(ProjectAutosave& autosave)
    {
#ifndef _WIN32
        namespace stdfs = std::filesystem;
        const std::string name = "Exalta\xC3\xA7\xC3\xA3o: 24.11.2026";
        const auto projects = read_saved_projects(autosave).value_or(std::vector<ProjectAutosave::ManagedProject>{});
        check(!projects.empty(), "raw_object_name_store_root_found");
        if (projects.empty())
            return;
        const stdfs::path root  = stdfs::u8path(projects.front().store_path).parent_path();
        const std::string start = Slic3r::GUI::JusPrin::installed_shell()->persistence()->document().project_id();
        const stdfs::path saved_projects = stdfs::path(JUSPRIN_SOURCE_DIR) / "tests" / "data" / "jusprin_project_store_raw_object_name";
        for (const auto& saved : stdfs::directory_iterator(saved_projects)) {
            if (!saved.is_directory())
                continue;
            const std::string id = saved.path().filename().string();
            stdfs::remove_all(root / id);
            stdfs::copy(saved.path(), root / id, stdfs::copy_options::recursive);
            check(autosave.open_managed_project(id), "raw_object_name_project_opens");
            check(m_plater->model().objects.size() == 1, "raw_object_name_model_loaded");
            check(!m_plater->model().objects.empty() && m_plater->model().objects.front()->name == name,
                  "raw_object_name_kept");
            const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
            check(m_plater->load_files(std::vector<boost::filesystem::path>{cube},
                  LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false).size() == 1,
                  "raw_object_name_second_object_added");
            check(autosave.save_now(), "raw_object_name_two_objects_saved");
            const std::string two_objects = autosave.current_version();
            const auto versions = autosave.history();
            check(!versions.empty() && versions.back().objects.size() == 2 &&
                      versions.back().objects.front().entry != versions.back().objects.front().resource.entry,
                  "raw_object_name_stored_file_reused_under_cleaned_name");
            m_plater->model().objects.back()->name = "second";
            check(autosave.save_now(), "raw_object_name_rename_saved");
            check(autosave.restore(two_objects), "raw_object_name_later_version_restored");
            check(m_plater->model().objects.size() == 2, "raw_object_name_restored_two_objects");
            check(!m_plater->model().objects.empty() && m_plater->model().objects.front()->name == name,
                  "raw_object_name_restored_exactly");
            check(autosave.open_managed_project(start), "raw_object_name_project_left");
            stdfs::remove_all(root / id);
        }
#else
        (void) autosave;
#endif
    }

    // Records every dialog Orca shows and closes it with OK, so a test never
    // waits for a person.
    struct ShownDialogs : UnansweredDialogObserver
    {
        std::vector<std::string> titles;
        int Enter(wxDialog* dialog) override
        {
            titles.emplace_back(dialog->GetTitle().ToStdString());
            return wxID_OK;
        }
        void print(const char* label) const
        {
            std::cerr << "HARNESS " << label << " count=" << titles.size();
            for (const auto& title : titles) std::cerr << " title=" << title;
            std::cerr << '\n';
        }
    };

    // Copies a 3MF, letting edit change its project settings.
    template<class Edit> bool rewrite_project_settings(const fs::path& source, const fs::path& target, Edit edit)
    {
        mz_zip_archive in;
        mz_zip_zero_struct(&in);
        if (!open_zip_reader(&in, source.string()))
            return false;
        mz_zip_archive out;
        mz_zip_zero_struct(&out);
        bool written = open_zip_writer(&out, target.string());
        for (mz_uint index = 0; written && index < mz_zip_reader_get_num_files(&in); ++index) {
            mz_zip_archive_file_stat stat;
            written = mz_zip_reader_file_stat(&in, index, &stat);
            if (!written || stat.m_is_directory)
                continue;
            size_t size = 0;
            void* data = mz_zip_reader_extract_to_heap(&in, index, &size, 0);
            written = data != nullptr;
            if (!written)
                break;
            std::string bytes(static_cast<const char*>(data), size);
            mz_free(data);
            if (std::string(stat.m_filename) == "Metadata/project_settings.config") {
                auto config = nlohmann::json::parse(bytes);
                edit(config);
                bytes = config.dump(4);
            }
            written = mz_zip_writer_add_mem(&out, stat.m_filename, bytes.data(), bytes.size(), MZ_DEFAULT_COMPRESSION);
        }
        written = written && mz_zip_writer_finalize_archive(&out);
        close_zip_writer(&out);
        close_zip_reader(&in);
        return written;
    }

    // A project made elsewhere can name a filament preset this app does not
    // have, with no parent preset. Orca asks whether that preset's G-code is
    // safe; the person's open answers it. Restoring JusPrin's own checkpoint
    // of the project must not ask again.
    void verify_unknown_preset_checkpoint(ProjectAutosave& autosave)
    {
        const std::string earlier_version = autosave.current_version();
        const fs::path exported = fs::path(data_dir()) / "unknown-preset-export.3mf";
        const fs::path foreign  = fs::path(data_dir()) / "unknown-preset.3mf";
        check(m_plater->export_3mf(exported, SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::SkipAuxiliary) >= 0,
              "unknown_preset_exported");
        check(rewrite_project_settings(exported, foreign,
                                       [](nlohmann::json& config) {
                                           for (auto& name : config.at("filament_settings_id"))
                                               name = "Harness PLA @Not Installed";
                                           config.erase("inherits_group");
                                       }),
              "unknown_preset_project_written");
        check(m_plater->new_project(true, true) != wxID_CANCEL, "unknown_preset_new_project");
        ShownDialogs open_dialogs;
        open_dialogs.Register();
        const auto loaded = m_plater->load_files(std::vector<boost::filesystem::path>{foreign.string()},
                                                 LoadStrategy::LoadModel | LoadStrategy::LoadConfig, false);
        open_dialogs.Unregister();
        // Not checked: the adapter torn down earlier in this run took the
        // file-load observer with it, so here Orca asks as it would in stock.
        open_dialogs.print("UNKNOWN_PRESET_OPEN_DIALOGS");
        check(!loaded.empty(), "unknown_preset_project_opened");
        const auto selected_filament = [this] { return m_app.preset_bundle->filaments.get_selected_preset().name; };
        const Preset& opened = m_app.preset_bundle->filaments.get_selected_preset();
        const std::string opened_name = opened.name;
        std::cerr << "HARNESS UNKNOWN_PRESET_OPENED filament=" << opened_name << '\n';
        check(opened.is_project_embedded && opened.inherits().empty(), "unknown_preset_has_no_parent");
        check(autosave.save_now(), "unknown_preset_checkpoint_saved");
        const std::string version = autosave.current_version();
        // Restoring the current version reloads nothing, so move on one first.
        m_plater->sidebar().add_filament();
        check(autosave.save_now(), "unknown_preset_later_checkpoint_saved");
        ShownDialogs restore_dialogs;
        restore_dialogs.Register();
        const bool restored = autosave.restore(version);
        restore_dialogs.Unregister();
        restore_dialogs.print("UNKNOWN_PRESET_RESTORE_DIALOGS");
        std::cerr << "HARNESS UNKNOWN_PRESET_RESTORED filament=" << selected_filament() << '\n';
        check(restored, "unknown_preset_checkpoint_restored");
        check(restore_dialogs.titles.empty(), "unknown_preset_checkpoint_restore_shows_no_dialog");
        // Every reload keeps the name the person saw. Orca rebuilds a preset
        // with no parent from the project's settings and names it after the
        // file it came from, which for a checkpoint added "(.3mf)".
        check(selected_filament() == opened_name, "unknown_preset_restore_keeps_name");
        // The restore saved a version holding the name it reloaded, so
        // restoring that version again would add to it.
        const std::string restored_version = autosave.current_version();
        m_plater->sidebar().add_filament();
        check(autosave.save_now(), "unknown_preset_edit_after_restore_saved");
        check(autosave.restore(restored_version), "unknown_preset_restored_again");
        std::cerr << "HARNESS UNKNOWN_PRESET_RESTORED_AGAIN filament=" << selected_filament() << '\n';
        check(selected_filament() == opened_name, "unknown_preset_second_restore_keeps_name");
        // Opening the project from Home reloads its newest checkpoint.
        const std::string project = project_with_version(autosave, autosave.current_version());
        const std::string other   = project_with_version(autosave, earlier_version);
        check(!project.empty() && !other.empty() && project != other, "unknown_preset_projects_found");
        check(autosave.open_managed_project(other), "unknown_preset_other_project_opened");
        check(autosave.open_managed_project(project), "unknown_preset_project_reopened");
        std::cerr << "HARNESS UNKNOWN_PRESET_REOPENED filament=" << selected_filament() << '\n';
        check(selected_filament() == opened_name, "unknown_preset_reopen_keeps_name");
        const Preset& reopened = m_app.preset_bundle->filaments.get_selected_preset();
        check(reopened.is_project_embedded && reopened.inherits().empty(), "unknown_preset_reopened_still_has_no_parent");
    }

    // tests/data/jusprin_project_store holds one project each released build
    // saved. This build opens every one: a change to the store's files that
    // an older project would fail needs a step that upgrades it
    // (StoredFormat.hpp). A project a newer build saved is refused with the
    // update message, and the open project stays open.
    void verify_released_project_store(ProjectAutosave& autosave)
    {
        namespace stdfs = std::filesystem;
        const auto projects = read_saved_projects(autosave).value_or(std::vector<ProjectAutosave::ManagedProject>{});
        check(!projects.empty(), "released_store_root_found");
        if (projects.empty())
            return;
        const stdfs::path root  = stdfs::u8path(projects.front().store_path).parent_path();
        const std::string start = Slic3r::GUI::JusPrin::installed_shell()->persistence()->document().project_id();
        const stdfs::path releases = stdfs::path(JUSPRIN_SOURCE_DIR) / "tests" / "data" / "jusprin_project_store";
        for (const auto& release : stdfs::directory_iterator(releases)) {
            if (!release.is_directory())
                continue;
            const std::string name = release.path().filename().string();
            for (const auto& saved : stdfs::directory_iterator(release.path())) {
                const std::string id = saved.path().filename().string();
                stdfs::remove_all(root / id);
                stdfs::copy(saved.path(), root / id, stdfs::copy_options::recursive);
                ShownDialogs dialogs;
                dialogs.Register();
                const bool opened = autosave.open_managed_project(id);
                dialogs.Unregister();
                dialogs.print("RELEASED_STORE_DIALOGS");
                check(opened, "released_store_" + name + "_opens");
                check(dialogs.titles.empty(), "released_store_" + name + "_opens_without_dialog");
                check(m_plater->model().objects.size() == 1, "released_store_" + name + "_model_loaded");
                const auto& document = Slic3r::GUI::JusPrin::installed_shell()->persistence()->document();
                check(document.project_id() == id, "released_store_" + name + "_document_loaded");
                check(!document.messages(document.active_conversation_id()).empty(),
                      "released_store_" + name + "_chat_loaded");
                check(autosave.open_managed_project(start), "released_store_" + name + "_left");

                const stdfs::path head = root / id / "HEAD";
                nlohmann::json index = nlohmann::json::parse(std::ifstream(head));
                index["schema"] = index["schema"].get<int>() + 1;
                std::ofstream(head, std::ios::trunc) << index.dump();
                check(!autosave.open_managed_project(id), "released_store_" + name + "_newer_refused");
                check(autosave.open_failure().ToStdString().find("newer version of JusPrin") != std::string::npos,
                      "released_store_" + name + "_newer_says_update");
                check(Slic3r::GUI::JusPrin::installed_shell()->persistence()->document().project_id() == start,
                      "released_store_" + name + "_newer_keeps_open_project");
                stdfs::remove_all(root / id);
            }
        }
    }

    // Double-clicking a project card on Home sends open_project twice. The
    // first open's load shows Orca's progress dialog, which lets events
    // through, so the second click's open runs inside the first. It does
    // nothing: no "Couldn't open project" dialog, and the first open
    // finishes. Here the second open runs on the first event that reaches
    // the progress dialog, which exists only while the first open loads.
    struct SecondOpenDuringLoad : wxEventFilter
    {
        std::function<void()> open;
        bool ran{false};
        int FilterEvent(wxEvent& event) override
        {
            if (!ran && dynamic_cast<Slic3r::GUI::ProgressDialog*>(event.GetEventObject()) != nullptr) {
                ran = true;
                open();
            }
            return Event_Skip;
        }
    };

    void verify_double_click_opens_once(ProjectAutosave& autosave)
    {
        auto* shell = Slic3r::GUI::JusPrin::installed_shell();
        const std::string start = shell->persistence()->document().project_id();
        std::string target;
        for (const auto& managed : read_saved_projects(autosave).value_or(std::vector<ProjectAutosave::ManagedProject>{}))
            if (managed.id != start) {
                target = managed.id;
                break;
            }
        check(!target.empty(), "double_click_has_another_project");
        if (target.empty())
            return;
        auto& home = shell->home_view()->backend();
        SecondOpenDuringLoad second;
        second.open = [&home, &target] { home.open_project(target); };
        ShownDialogs dialogs;
        dialogs.Register();
        wxEvtHandler::AddFilter(&second);
        home.open_project(target);
        wxEvtHandler::RemoveFilter(&second);
        dialogs.Unregister();
        dialogs.print("DOUBLE_CLICK_DIALOGS");
        check(second.ran, "double_click_second_open_runs_inside_first");
        check(dialogs.titles.empty(), "double_click_shows_no_dialog");
        check(shell->persistence()->document().project_id() == target, "double_click_opens_the_project");
        check(autosave.error().empty(), "double_click_leaves_no_save_error");
        check(autosave.open_managed_project(start), "double_click_back_to_start");
    }

    // The saved project holding `version`, or nothing.
    std::string project_with_version(ProjectAutosave& autosave, const std::string& version)
    {
        for (const auto& managed : read_saved_projects(autosave).value_or(std::vector<ProjectAutosave::ManagedProject>{}))
            if (std::filesystem::is_directory(std::filesystem::u8path(managed.store_path) / "versions" / version))
                return managed.id;
        return {};
    }

    // The active plate as the shell's workspace reads it now.
    const WorkspacePlate* active_plate(const WorkspaceSnapshot& snapshot) const
    {
        for (const WorkspacePlate& plate : snapshot.plates)
            if (plate.active)
                return &plate;
        return nullptr;
    }

    // OrcaSlicer's own check refuses Bambu PETG HF on the Cool Plate and
    // starts nothing. The shell's workspace records why, in the print-issue
    // monitor's words, inside the call that asked; the record stays through a
    // second refusal and goes when the plate slices.
    void verify_slice_failure()
    {
        auto* shell = Slic3r::GUI::JusPrin::installed_shell();
        IWorkspace* workspace = shell ? shell->workspace() : nullptr;
        check(workspace != nullptr, "slice_failure_shell_workspace");
        if (workspace == nullptr) {
            finish();
            return;
        }
        check(m_plater->new_project(true, true) != wxID_CANCEL, "slice_failure_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        check(m_plater->load_files(std::vector<boost::filesystem::path>{cube},
                                   LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false)
                      .size() == 1,
              "slice_failure_cube_loaded");
        check(m_plater->get_partplate_list().get_plate(0)->add_instance(0, 0, true) == 0, "slice_failure_cube_centred");
        m_plater->canvas3D()->reload_scene(true, true);
        check(JusPrin::SetupCommands::select_filament_preset(*m_plater, 0, "Bambu PETG HF @BBL X1C"), "slice_failure_petg_hf_selected");
        const auto select_plate_type = [this](const char* name) {
            ConfigOptionEnum<BedType> plate;
            return plate.deserialize(name) && JusPrin::SetupCommands::select_bed_type(*m_plater, int(plate.value));
        };
        check(select_plate_type("Cool Plate"), "slice_failure_cool_plate_selected");
        const auto settled = [this] { return !m_plater->is_background_process_update_scheduled(); };
        wait_until(settled, 10000, [this, workspace, select_plate_type, settled](bool) {
            const WorkspaceSnapshot before = workspace->snapshot();
            check(workspace->start_slice(before.active_plate, false).succeeded(), "slice_failure_start_returns");
            const WorkspaceSnapshot refused = workspace->snapshot();
            const WorkspacePlate*   plate   = active_plate(refused);
            check(!refused.slicing.running && plate != nullptr && !plate->sliced, "slice_failure_nothing_runs");
            const bool recorded = plate != nullptr && plate->slice_failure && plate->slice_failure->kind == SliceFailureKind::Refused;
            check(recorded, "slice_failure_recorded_inside_the_call");
            // OrcaSlicer's own message, built as Plater builds it. Its English
            // catalogue rewords this string, and on Windows the source text
            // is shown instead, so the expected text goes through the same
            // translation lookup rather than naming one of the two.
            const std::string orca_words = Slic3r::format(
                _u8L("Plate %d: %s is not suggested for use printing filament %s (%s). "
                     "If you still want to do this print job, please set this filament\'s bed temperature to a number that is not zero."),
                1, "Cool Plate", 1, "Bambu PETG HF");
            check(recorded && plate->slice_failure->severity == "blocker" &&
                      plate->slice_failure->message.find(orca_words) != std::string::npos &&
                      plate->slice_failure->code == "filament_not_match_bed_type",
                  "slice_failure_in_orca_words");
            check(refused.revision > before.revision, "slice_failure_advances_the_revision");
            if (recorded)
                std::cerr << "HARNESS SLICE_FAILURE kind=refused message='" << plate->slice_failure->message << "' setting='"
                          << plate->slice_failure->setting << "' code='" << plate->slice_failure->code << "' sequence="
                          << plate->slice_failure->sequence << '\n';
            // Orca's own entry, which a Slice press reaches: the same refusal,
            // so the same failure, and no new revision.
            const std::uint64_t sequence = recorded ? plate->slice_failure->sequence : 0;
            m_plater->reslice();
            const WorkspaceSnapshot again = workspace->snapshot();
            const WorkspacePlate*   still = active_plate(again);
            check(still != nullptr && still->slice_failure && still->slice_failure->sequence == sequence &&
                      again.revision == refused.revision,
                  "slice_failure_repeated_refusal_is_the_same_failure");

            // A plate that takes the filament slices, and the reason goes.
            check(select_plate_type("Textured PEI Plate"), "slice_failure_textured_plate_selected");
            wait_until(settled, 10000, [this, workspace](bool) {
                const WorkspaceSnapshot fixed = workspace->snapshot();
                check(workspace->start_slice(fixed.active_plate, false).succeeded() && workspace->snapshot().slicing.running,
                      "slice_failure_fixed_plate_starts");
                check(!active_plate(workspace->snapshot())->slice_failure, "slice_failure_cleared_when_a_run_starts");
                wait_until([this, workspace] {
                    const WorkspaceSnapshot now = workspace->snapshot();
                    return !now.slicing.running && active_plate(now) != nullptr && active_plate(now)->sliced;
                }, 120000, [this, workspace](bool sliced) {
                    check(sliced, "slice_failure_fixed_plate_sliced");
                    const WorkspacePlate* plate = active_plate(workspace->snapshot());
                    check(plate != nullptr && !plate->slice_failure, "slice_failure_absent_once_sliced");
                    verify_calibration();
                });
            });
        });
    }

    // A person's project with one object and an unsaved filament edit of
    // their own, named so its version can be found after it is closed.
    // Returns the edited first nozzle temperature.
    int person_project_with_unsaved_edit(const std::string& name)
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, name + "_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        check(m_plater->load_files(std::vector<boost::filesystem::path>{cube},
                                   LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false)
                      .size() == 1,
              name + "_cube_loaded");
        check(m_plater->get_partplate_list().get_plate(0)->add_instance(0, 0, true) == 0, name + "_cube_on_the_plate");
        m_plater->canvas3D()->reload_scene(true, true);
        m_plater->set_project_name(from_u8(name));
        // The project's own first filament, which its versions save.
        check(JusPrin::SetupCommands::select_filament_preset(*m_plater, 0, kCalibrationFilament), name + "_stock_filament_in_slot");
        PresetCollection&  filaments = m_app.preset_bundle->filaments;
        // Edited where the sidebar's edit button edits it: the tab may still
        // hold a preset an earlier scenario saved.
        filaments.discard_current_changes();
        check(m_app.get_tab(Preset::TYPE_FILAMENT)->select_preset(kCalibrationFilament) &&
                  filaments.get_selected_preset_name() == kCalibrationFilament,
              name + "_stock_filament_edited");
        DynamicPrintConfig edited    = filaments.get_edited_preset().config;
        auto&              values    = edited.option<ConfigOptionInts>("nozzle_temperature")->values;
        for (int& value : values) value = (value == 223 ? 224 : 223);
        m_app.get_tab(Preset::TYPE_FILAMENT)->load_config(edited);
        check(filaments.current_is_dirty(), name + "_unsaved_filament_edit");
        return values.front();
    }

    // The scaling the screen has that this DPI-unaware process does not see
    // (shell_harness.cpp's desktop_scale).
    static double desktop_scale()
    {
#ifdef _WIN32
        HDC       hdc      = ::GetDC(nullptr);
        const int physical = ::GetDeviceCaps(hdc, DESKTOPHORZRES);
        const int logical  = ::GetDeviceCaps(hdc, HORZRES);
        ::ReleaseDC(nullptr, hdc);
        if (logical > 0 && physical > 0)
            return double(physical) / double(logical);
#endif
        return 1.0;
    }

    // With JUSPRIN_CALIBRATION_CAPTURE set to a folder, the application
    // window as it is on the screen, for a person to look at each step.
    void capture_window(const std::string& name)
    {
        const char* folder = std::getenv("JUSPRIN_CALIBRATION_CAPTURE");
        if (folder == nullptr || *folder == '\0')
            return;
        std::filesystem::create_directories(std::filesystem::u8path(folder));
        const double scale   = desktop_scale();
        const wxRect logical = m_app.mainframe->GetScreenRect();
        const wxRect rect(int(logical.x * scale), int(logical.y * scale), int(logical.width * scale), int(logical.height * scale));
        wxScreenDC screen;
        wxBitmap   bitmap(rect.GetWidth(), rect.GetHeight());
        {
            wxMemoryDC memory(bitmap);
            memory.Blit(0, 0, rect.GetWidth(), rect.GetHeight(), &screen, rect.GetLeft(), rect.GetTop());
        }
        const std::string file = (std::filesystem::u8path(folder) / (name + ".png")).u8string();
        check(bitmap.IsOk() && bitmap.ConvertToImage().SaveFile(wxString::FromUTF8(file), wxBITMAP_TYPE_PNG),
              "calibration_window_" + name);
    }

    // Lets the event loop paint for a moment, then captures the window.
    void captured_then(const std::string& name, std::function<void()> then)
    {
        m_app.mainframe->Raise();
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        wait_until([until] { return std::chrono::steady_clock::now() >= until; }, 3000, [this, name, then](bool) {
            capture_window(name);
            then();
        });
    }

    // The sliced plate in Preview, coloured by the value the test varies.
    void preview_captured_then(libvgcode::EViewType view, const std::string& name, std::function<void()> then)
    {
        m_app.mainframe->select_tab(TAB_ID_PREVIEW);
        // Preview loads a new slice when it is first drawn, which sets its
        // own colouring; it is set once that has happened.
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        wait_until([until] { return std::chrono::steady_clock::now() >= until; }, 3000, [this, view, name, then](bool) {
            GLCanvas3D* preview = m_plater->get_preview_canvas3D();
            preview->get_gcode_viewer().set_view_type(view);
            preview->set_as_dirty();
            preview->request_extra_frame();
            captured_then(name, [this, then] {
                m_app.mainframe->select_tab(TAB_ID_PREPARE);
                then();
            });
        });
    }

    // The newest version saved of a managed project, by its name: one
    // setting as its project_settings.config holds it.
    std::string saved_project_setting(ProjectAutosave& autosave, const std::string& project, const std::string& key)
    {
        for (const auto& managed : read_saved_projects(autosave).value_or(std::vector<ProjectAutosave::ManagedProject>{})) {
            if (managed.name != project)
                continue;
            std::filesystem::path newest;
            std::error_code       error;
            for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::u8path(managed.store_path) / "versions", error))
                if (std::filesystem::is_regular_file(entry.path() / "metadata.3mf") &&
                    (newest.empty() || entry.last_write_time() > std::filesystem::last_write_time(newest)))
                    newest = entry.path();
            if (newest.empty())
                return {};
            mz_zip_archive archive;
            mz_zip_zero_struct(&archive);
            if (!open_zip_reader(&archive, (newest / "metadata.3mf").u8string()))
                return {};
            size_t size = 0;
            void*  data = mz_zip_reader_extract_file_to_heap(&archive, "Metadata/project_settings.config", &size, 0);
            close_zip_reader(&archive);
            if (data == nullptr)
                return {};
            const auto config = nlohmann::json::parse(std::string(static_cast<const char*>(data), size));
            mz_free(data);
            const auto& value = config.value(key, nlohmann::json());
            return value.is_array() && !value.empty() ? value.front().get<std::string>() : value.is_string() ? value.get<std::string>() : "";
        }
        return {};
    }

    // One test from a person's project with an unsaved preset edit, as the
    // popup path makes it (handoff 5.1 and 5.3): the person's project is
    // saved and released through the open path, the empty calibration
    // project opens with its chat, and the test is made in that project,
    // which keeps its identity, its chat and its name across the generator's
    // own new project. The window captured before and after.
    void generate_test(const std::string& label, CalibrationRequest request, CalibMode mode,
                       std::function<void(CalibrationResult)> then)
    {
        auto*             shell     = Slic3r::GUI::JusPrin::installed_shell();
        IWorkspace&       workspace = *shell->workspace();
        ProjectAutosave&  autosave  = *shell->autosave();
        const std::string person    = "Person " + label;
        const int         edited    = person_project_with_unsaved_edit(person);
        captured_then(label + "-1-person-project", [this, &workspace, &autosave, label, request, mode, person, edited, then]() mutable {
            PresetCollection&     filaments = m_app.preset_bundle->filaments;
            auto*                 shell     = Slic3r::GUI::JusPrin::installed_shell();
            auto&                 persistence = *shell->persistence();
            const std::string     name      = "Calibration · " + label;
            ProjectOpenRequest    open;
            open.new_project = true;
            open.name        = name;
            LoadReport report;
            check(workspace.open_project(open, report).succeeded(), label + "_calibration_project_opened");
            shell->agent_pane()->web_view().host().open_calibration_chat({person, kCalibrationFilament, "Workshop", {}, {}},
                                                                         /*start=*/true);
            // The person's project, edits included, was saved before any
            // preset was edited for the test.
            check(saved_project_setting(autosave, person, "nozzle_temperature") == std::to_string(edited),
                  label + "_version_saved_with_the_unsaved_edit");
            check(autosave.save_now(), label + "_calibration_project_saved");
            const auto home = [&autosave] {
                std::set<std::string> ids;
                for (const auto& managed : read_saved_projects(autosave).value_or(std::vector<ProjectAutosave::ManagedProject>{}))
                    ids.insert(managed.id);
                return ids;
            };
            const std::set<std::string> home_before = home();
            const std::string project     = persistence.document().project_id();
            const std::string chat        = persistence.document().active_conversation_id();
            const std::size_t messages    = persistence.document().messages(chat).size();
            CalibrationResult made;
            CommandResult     generated = CommandResult::success();
            persistence.continuing_project([&] { generated = workspace.generate_calibration(request, made); });
            check(generated.succeeded(), label + "_generated");
            if (!generated.succeeded()) std::cerr << "HARNESS CALIBRATION " << label << " refused: " << generated.message << '\n';
            // One project: its identity, its chat and its name carry across
            // the generator's own new project, and no second project is saved.
            check(persistence.document().project_id() == project, label + "_keeps_the_project_identity");
            check(persistence.document().active_conversation_id() == chat &&
                      persistence.document().messages(chat).size() == messages,
                  label + "_keeps_the_chat");
            const WorkspaceSnapshot now = workspace.snapshot();
            check(made.project_name == name && now.setup.project_name == name, label + "_project_named");
            check(autosave.save_now(), label + "_test_saved_in_the_project");
            // The calibration project held no model until now, so this is its
            // first save and it joins Home (an empty project stays in memory
            // until it holds a model). No other project joins.
            std::set<std::string> home_expected = home_before;
            home_expected.insert(project);
            const std::set<std::string> home_after = home();
            check(home_after == home_expected, label + "_home_gains_only_the_calibration_project");
            std::cerr << "HARNESS CALIBRATION " << label << " home=" << home_before.size() << " -> " << home_after.size()
                      << " project=" << project << " -> " << persistence.document().project_id() << '\n';
            check(!now.plates.empty() && now.plates.front().id == made.plate && !made.objects.empty() &&
                      made.objects.size() == m_plater->model().objects.size() &&
                      std::all_of(made.objects.begin(), made.objects.end(), [&now](const ObjectId& id) {
                          const auto& objects = now.plates.front().objects;
                          return std::any_of(objects.begin(), objects.end(), [&id](const WorkspaceObject& object) { return object.id == id; });
                      }),
                  label + "_plate_holds_the_test");
            const Calib_Params& applied = m_plater->get_partplate_list().get_current_fff_print().calib_params();
            check(applied.mode == mode, label + "_print_mode");
            if (request.start)
                check(applied.start == *made.start && *made.start == *request.start && applied.end == *request.end,
                      label + "_print_range_matches");
            // The workspace fact the calibration skill reads: present while
            // the plate's print holds the steps; a flow test needs none.
            const auto& fact = now.plates.front().calibration;
            check(mode == CalibMode::Calib_None ? !fact :
                      fact && fact->start == applied.start && fact->end == applied.end &&
                          fact->test == (mode == CalibMode::Calib_Temp_Tower ? "temperature" : "pressure_advance"),
                  label + "_workspace_reports_the_steps");
            check(filaments.get_edited_preset().config.option<ConfigOptionInts>("nozzle_temperature")->values.front() != edited,
                  label + "_person_edit_not_carried_into_the_test");
            std::cerr << "HARNESS CALIBRATION " << label << " objects=" << made.objects.size() << " first=\""
                      << made.object_names.front() << "\" mode=" << int(applied.mode) << " start=" << applied.start
                      << " end=" << applied.end << " step=" << applied.step << " messages=" << made.messages.size()
                      << " filament_dirty=" << listed(filaments.current_dirty_options()) << '\n';
            // The test is the one project of its name, saved under it.
            const auto projects = read_saved_projects(autosave).value_or(std::vector<ProjectAutosave::ManagedProject>{});
            check(std::count_if(projects.begin(), projects.end(),
                                [&name](const auto& managed) { return managed.name == name; }) == 1,
                  label + "_one_project_for_the_test");
            captured_then(label + "-2-test-project", [then, made] { then(made); });
        });
    }

    // calibration_generate's workspace command: each of the three tests,
    // then what a saved test is when reopened, then saving a result as a
    // calibrated copy.
    void verify_calibration()
    {
        auto* shell = Slic3r::GUI::JusPrin::installed_shell();
        check(shell != nullptr && shell->workspace() != nullptr && shell->autosave() != nullptr, "calibration_shell_workspace");
        if (shell == nullptr || shell->workspace() == nullptr || shell->autosave() == nullptr) {
            finish();
            return;
        }
        CalibrationRequest flow;
        flow.test = CalibrationTest::Flow;
        // calib_flowrate keeps its ratios on the tiles, not on the print.
        generate_test("Flow", flow, CalibMode::Calib_None, [this](CalibrationResult) {
            CalibrationRequest pressure;
            pressure.test = CalibrationTest::PressureAdvance;
            generate_test("Pressure advance", pressure, CalibMode::Calib_PA_Tower, [this](CalibrationResult tower) {
                check(tower.start == 0. && tower.end == 0.1 && tower.step == 0.002, "pressure_advance_dialog_defaults_applied");
                IWorkspace& workspace = *Slic3r::GUI::JusPrin::installed_shell()->workspace();
                slice_then(workspace, "pressure_advance", [this, &workspace](bool sliced) {
                    check(sliced, "pressure_advance_sliced");
                    preview_captured_then(libvgcode::EViewType::PressureAdvance, "Pressure advance-3-sliced-preview", [this, &workspace] {
                        verify_calibrated_copy_without_test_edits(workspace);
                        captured_then("Pressure advance-4-saved-as-calibrated-copy", [this, &workspace] {
                        check(m_app.get_tab(Preset::TYPE_FILAMENT)->select_preset(kCalibrationFilament) &&
                                  m_app.preset_bundle->filaments.get_selected_preset_name() == kCalibrationFilament,
                              "calibration_stock_filament_reselected");
                        CalibrationRequest temperature;
                        temperature.test  = CalibrationTest::Temperature;
                        temperature.start = 250;
                        temperature.end   = 230;
                        generate_test("Temperature", temperature, CalibMode::Calib_Temp_Tower,
                                      [this, &workspace, temperature](CalibrationResult made) {
                                          check(made.step == 5., "temperature_step_is_the_towers");
                                          verify_reopened_calibration(workspace, temperature);
                                      });
                        });
                    });
                });
            });
        });
    }

    // The temperature range of a sliced plate after its first layer, which
    // has a setting of its own, in whole degrees from the preview's layers.
    std::pair<long, long> sliced_temperatures(IWorkspace& workspace, PlateId plate)
    {
        long low = 100000, high = -1;
        for (std::size_t first = 0;;) {
            const SliceInspection inspected = workspace.inspect_slice({plate, SliceInspectRequest::View::Layers, first, 1000});
            for (const SliceLayer& layer : inspected.layers)
                if (layer.index > 0 && layer.temperature_max > 0)
                    low = std::min(low, std::lround(layer.temperature_min)), high = std::max(high, std::lround(layer.temperature_max));
            first += inspected.layers.size();
            if (inspected.layers.empty() || first >= inspected.layer_count)
                break;
        }
        return {low, high};
    }

    void slice_then(IWorkspace& workspace, const std::string& label, std::function<void(bool)> then)
    {
        const PlateId plate = workspace.snapshot().plates.front().id;
        check(workspace.start_slice(plate, true).succeeded(), label + "_slice_started");
        wait_until([&workspace] {
            const WorkspaceSnapshot now = workspace.snapshot();
            return !now.slicing.running && !now.plates.empty() && now.plates.front().sliced;
        }, 120000, std::move(then));
    }

    // Fact 2 of the calibration handoff: the test slices as a tower of
    // temperatures; saved and reopened, the steps are gone, and the
    // workspace says so. (Set again on the reopened plate's print they came
    // back, 2026-10-21; Kenneth chose the workspace fact over that seam.)
    void verify_reopened_calibration(IWorkspace& workspace, CalibrationRequest request)
    {
        slice_then(workspace, "calibration_generated", [this, &workspace, request](bool sliced) {
            check(sliced, "calibration_generated_sliced");
            const auto generated = sliced_temperatures(workspace, workspace.snapshot().plates.front().id);
            std::cerr << "HARNESS CALIBRATION generated temperatures " << generated.first << ".." << generated.second << '\n';
            check(generated.first == *request.end && generated.second == *request.start, "calibration_generated_slices_the_range");
            preview_captured_then(libvgcode::EViewType::Temperature, "Temperature-3-sliced-preview", [this, &workspace] {
                const fs::path saved = fs::path(data_dir()) / "temperature-test.3mf";
                check(m_plater->export_3mf(saved, SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::ShareMesh) >= 0,
                      "calibration_test_saved");
                LoadReport         report;
                ProjectOpenRequest open;
                open.path = saved.string();
                check(workspace.open_project(open, report).succeeded(), "calibration_reopened");
                check(m_plater->get_partplate_list().get_current_fff_print().calib_mode() == CalibMode::Calib_None,
                      "calibration_reopened_has_no_steps");
                check(!workspace.snapshot().plates.front().calibration, "calibration_reopened_workspace_reports_no_steps");
                captured_then("Temperature-4-test-reopened", [this, &workspace] {
                    slice_then(workspace, "calibration_reopened", [this, &workspace](bool sliced) {
                        check(sliced, "calibration_reopened_sliced");
                        const auto plain = sliced_temperatures(workspace, workspace.snapshot().plates.front().id);
                        std::cerr << "HARNESS CALIBRATION reopened temperatures " << plain.first << ".." << plain.second << '\n';
                        check(plain.first == plain.second, "calibration_reopened_slices_one_temperature");
                        preview_captured_then(libvgcode::EViewType::Temperature, "Temperature-5-reopened-preview",
                                              [this, &workspace] { verify_calibrated_copy(workspace); });
                    });
                });
            });
        });
    }

    // A result saved as a named copy of a stock filament: the stock one
    // cannot be overwritten, the copy is saved and selected, and a second
    // result under the same name updates it.
    void verify_calibrated_copy(IWorkspace& workspace)
    {
        PresetCollection& filaments = m_app.preset_bundle->filaments;
        const std::string base      = filaments.get_selected_preset_name();
        const SettingsTarget slot{SettingsScope::Filament, {}, base};
        const bool stock = filaments.get_selected_preset().is_system;
        const auto temperatures = [&filaments](int value) {
            std::string text;
            for (std::size_t index = 0; index < filaments.get_edited_preset().config.option<ConfigOptionInts>("nozzle_temperature")->values.size(); ++index)
                text += (text.empty() ? "" : ",") + std::to_string(value);
            return text;
        };
        if (stock) {
            const auto in_place = workspace.preview_settings({{{"nozzle_temperature", temperatures(235)}}, slot, base});
            // Orca's next free copy name: an earlier scenario took "- Copy".
            check(!in_place.issues.empty() && in_place.issues.front().code == "read_only_preset" &&
                      in_place.issues.front().suggestions.size() == 1 &&
                      in_place.issues.front().suggestions.front().rfind(base + " - Copy", 0) == 0,
                  "calibrated_copy_stock_is_read_only");
        }
        const std::string copy = base + " · " + m_app.preset_bundle->printers.get_selected_preset_name() + " calibrated";
        SettingsPreview   applied;
        const SettingsPatch first{{{"nozzle_temperature", temperatures(235)}, {"nozzle_temperature_initial_layer", temperatures(235)}},
                                  slot, copy};
        const auto first_preview = workspace.preview_settings(first);
        check(first_preview.valid, "calibrated_copy_preview_valid");
        for (const auto& issue : first_preview.issues) std::cerr << "HARNESS CALIBRATION copy issue " << issue.code << ": " << issue.message << '\n';
        check(workspace.apply_settings(first, previewed_changes(first_preview), applied).succeeded() && applied.saved_as == copy &&
                  filaments.get_selected_preset_name() == copy && !filaments.current_is_dirty(),
              "calibrated_copy_saved_and_selected");
        const auto copies = [&filaments, &copy] {
            return std::count_if(filaments.begin(), filaments.end(), [&copy](const Preset& preset) { return preset.name == copy; });
        };
        const SettingsTarget own{SettingsScope::Filament, {}, copy};
        const SettingsPatch second{{{"nozzle_temperature", temperatures(240)}}, own, copy};
        const auto second_preview = workspace.preview_settings(second);
        check(second_preview.valid && workspace.apply_settings(second, previewed_changes(second_preview), applied).succeeded() &&
                  applied.saved_as == copy && copies() == 1 &&
                  filaments.find_preset(copy, false)->config.option<ConfigOptionInts>("nozzle_temperature")->values.front() == 240,
              "calibrated_copy_second_result_updates_it");
        captured_then("Temperature-6-saved-as-calibrated-copy", [this] { finish(); });
    }

    // The pressure-advance tower edits the filament for itself
    // (slow_down_layer_time); saving the result as a copy would save that
    // too. Preview names the edit with the value it replaces, so the copy can
    // keep the saved one.
    void verify_calibrated_copy_without_test_edits(IWorkspace& workspace)
    {
        PresetCollection& filaments = m_app.preset_bundle->filaments;
        const std::string base      = filaments.get_selected_preset_name();
        const std::string saved     = filaments.get_selected_preset().config.opt_serialize("slow_down_layer_time");
        const std::string copy      = base + " · PA calibrated";
        const SettingsTarget slot{SettingsScope::Filament, {}, base};
        // One value per entry the list holds (Bambu's X1C filaments hold two).
        const auto as_list = [&filaments](const char* key, const std::string& value) {
            const auto* option = dynamic_cast<const ConfigOptionVectorBase*>(filaments.get_edited_preset().config.option(key));
            std::string text;
            for (std::size_t index = 0; index < (option != nullptr ? option->size() : 1); ++index)
                text += (text.empty() ? "" : ",") + value;
            return text;
        };
        SettingsPatch patch{{{"enable_pressure_advance", as_list("enable_pressure_advance", "1")},
                             {"pressure_advance", as_list("pressure_advance", "0.032")}},
                            slot, copy};
        const auto preview = workspace.preview_settings(patch);
        const auto swept   = std::find_if(preview.warnings.begin(), preview.warnings.end(),
                                          [](const SettingIssue& issue) { return issue.code == "saves_unsaved_edits"; });
        check(swept != preview.warnings.end() &&
                  std::find(swept->allowed.begin(), swept->allowed.end(), "slow_down_layer_time") != swept->allowed.end() &&
                  swept->message.find("slow_down_layer_time (saved value " + saved + ")") != std::string::npos,
              "calibration_test_edit_named_with_its_saved_value");
        if (swept != preview.warnings.end()) std::cerr << "HARNESS CALIBRATION " << swept->message << '\n';
        if (swept != preview.warnings.end())
            for (const std::string& key : swept->allowed)
                patch.changes[key] = filaments.get_selected_preset().config.opt_serialize(key);
        SettingsPreview applied;
        const auto clean = workspace.preview_settings(patch);
        check(clean.valid && workspace.apply_settings(patch, previewed_changes(clean), applied).succeeded() && applied.saved_as == copy,
              "calibration_clean_copy_saved");
        const Preset* saved_copy = filaments.find_preset(copy, false);
        check(saved_copy != nullptr && saved_copy->config.opt_serialize("slow_down_layer_time") == saved &&
                  saved_copy->config.opt_serialize("pressure_advance").find("0.032") == 0,
              "calibration_clean_copy_keeps_only_the_result");
    }

    // Polls on a timer so the event loop, and the backup's hand-offs to it,
    // keep running.
    void wait_until(std::function<bool()> ready, int timeout_ms, std::function<void(bool)> then)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        m_poll              = std::make_unique<wxTimer>();
        m_poll->Bind(wxEVT_TIMER, [this, ready, then, deadline](wxTimerEvent&) {
            const bool ok = ready();
            if (!ok && std::chrono::steady_clock::now() < deadline)
                return;
            m_poll->Stop();
            m_app.CallAfter([then, ok] { then(ok); });
        });
        m_poll->Start(50);
    }

    std::size_t model_index(ObjectId id) const
    {
        const ModelObjectPtrs& objects = m_plater->model().objects;
        for (std::size_t index = 0; index < objects.size(); ++index)
            if (objects[index]->id().id == id.value())
                return index;
        return invalid_index;
    }

    std::size_t transform_event_count() const
    {
        return static_cast<std::size_t>(std::count_if(m_changes.begin(), m_changes.end(), [](const WorkspaceChanged& change) {
            return has_reason(change.reasons, WorkspaceChangeReasons::Transform);
        }));
    }

    void fail(const std::string& message)
    {
        std::cerr << "HARNESS ERROR " << message << '\n';
        ++m_failures;
        finish();
    }

    void finish()
    {
        if (m_finished)
            return;
        m_finished = true;
        m_subscription.reset();
        m_workspace.reset();
        const int result = m_failures == 0 ? 0 : 1;
        std::cerr << "HARNESS RESULT " << (result == 0 ? "PASS" : "FAIL") << " failures=" << m_failures << '\n';
        m_state->result = result;
        m_state->stop = true;
        // On macOS Orca adds each web view's script handler from a CallAfter
        // that waits on the page in a nested event loop, and in this harness,
        // which does its work in one synchronous run, the first one has not
        // returned by now, so Orca has not run post_init. Closing the frame
        // ends that wait, and the web view setup and post_init it held back
        // then run against destroyed windows. This harness cannot use Orca's
        // normal shutdown until post_init completes; the shell harness covers
        // normal shutdown separately. End this process with the check result.
        if (m_app.mainframe == nullptr || !m_app.post_initialized()) {
            std::cerr.flush();
            std::_Exit(result);
        }
        // Leave the way the application leaves, as the shell harness does: a
        // forced close runs MainFrame::shutdown(), which clears the backup
        // callback and stops background threads, and the loop ends once the
        // frame is gone. ExitMainLoop() skipped that, and a backup posted
        // shortly after a model load then reached a deleted frame. Deferred
        // so nothing on the current stack uses the frame after shutdown.
        m_app.CallAfter([frame = m_app.mainframe] { frame->Close(true); });
    }

    static constexpr std::size_t invalid_index = static_cast<std::size_t>(-1);
    // A stock filament of the harness's Bambu X1C, for the calibration checks.
    static constexpr const char* kCalibrationFilament = "Bambu PLA Basic @BBL X1C";

    GUI_App&                              m_app;
    std::shared_ptr<HarnessState>         m_state;
    Plater*                               m_plater{nullptr};
    std::unique_ptr<OrcaWorkspaceAdapter> m_workspace;
    WorkspaceSubscription                 m_subscription;
    std::vector<WorkspaceChanged>         m_changes;
    WorkspaceSubscription                 m_edit_subscription;
    std::vector<WorkspaceEdit>            m_edits;
    ObjectId                              m_first;
    ObjectId                              m_second;
    ObjectId                              m_duplicate;
    std::size_t                           m_transform_events_before{0};
    int                                   m_failures{0};
    bool                                  m_finished{false};
    std::unique_ptr<CanvasPresentationController> m_manual_controller;
    std::unique_ptr<wxTimer>              m_poll;
};

void start_when_ready(GUI_App& app, const std::shared_ptr<HarnessState>& state)
{
    if (state->stop)
        return;
    if (std::chrono::steady_clock::now() >= state->deadline) {
        std::cerr << "HARNESS ERROR application did not become ready before timeout\n";
        state->result = 1;
        state->stop = true;
        app.ExitMainLoop();
        return;
    }
    if (app.mainframe != nullptr && app.plater() != nullptr) {
        auto scenario = std::make_shared<Scenario>(app, state);
        state->runner = scenario;
        scenario->start();
        return;
    }
    app.CallAfter([&app, state] { start_when_ready(app, state); });
}

} // namespace
} // namespace Slic3r::GUI::JusPrin::Workspace

int main(int argc, char** argv)
{
    using namespace Slic3r;
    using namespace Slic3r::GUI;
    using namespace Slic3r::GUI::JusPrin::Workspace;

    // As the app's own main does (src/OrcaSlicer.cpp): boost::filesystem reads
    // a std::string path as UTF-8. Without it, on Windows, OrcaSlicer's 3MF
    // reader does not find a file whose name has a character outside ASCII.
    boost::nowide::nowide_filesystem();

    const fs::path original_directory = fs::current_path();
    const fs::path data_directory = fs::temp_directory_path() / fs::unique_path("jusprin-workspace-%%%%-%%%%-%%%%");
    fs::create_directories(data_directory / "log");
    fs::copy_file(fs::path(JUSPRIN_SOURCE_DIR) / "tests/data/jusprin/harness.conf",
                  data_directory / (std::string(SLIC3R_APP_KEY) + ".conf"), fs::copy_option::overwrite_if_exists);

    const fs::path resources = fs::path(JUSPRIN_SOURCE_DIR) / "resources";
    set_resources_dir(resources.string());
    set_var_dir((resources / "images").string());
    set_local_dir((resources / "i18n").string());
    set_sys_shapes_dir((resources / "shapes").string());
    set_custom_gcodes_dir((resources / "custom_gcodes").string());
    // First launch looks for OrcaSlicer and JusPrin 1 in their real folders.
    // OrcaSlicer's is named as one that does not exist. JusPrin 1's has no
    // variable, so the Printers step may list the person's JusPrin 1 printers
    // (it only reads them); a run that reaches that step chooses its way.
    {
        const std::string none = (data_directory / "no-such-install").string();
#ifdef _WIN32
        _putenv_s("JUSPRIN_ORCA_DATADIR", none.c_str());
#else
        setenv("JUSPRIN_ORCA_DATADIR", none.c_str(), 1);
#endif
    }
    set_data_dir(data_directory.string());
    set_temporary_dir(data_directory.string());
    save_main_thread_id();

    auto state = std::make_shared<HarnessState>();
    std::vector<char*> gui_arguments;
    gui_arguments.reserve(static_cast<std::size_t>(argc));
    gui_arguments.emplace_back(argv[0]);
    for (int index = 1; index < argc; ++index) {
        const std::string argument(argv[index]);
        if (argument == "--manual-stock")
            state->mode = HarnessState::Mode::ManualStock;
        else if (argument == "--manual-jusprin")
            state->mode = HarnessState::Mode::ManualJusPrin;
        else if (argument == "--crash-write" || argument == "--crash-verify") {
            if (index + 2 >= argc) {
                std::cerr << argument << " requires a store root and publication stage\n";
                return 2;
            }
            state->mode = argument == "--crash-write" ? HarnessState::Mode::CrashWrite : HarnessState::Mode::CrashVerify;
            state->crash_root = std::filesystem::absolute(argv[++index]);
            state->crash_stage = argv[++index];
            if (state->crash_stage != "resources" && state->crash_stage != "version" && state->crash_stage != "head")
                return 2;
        }
        else
            gui_arguments.emplace_back(argv[index]);
    }
    std::thread installer([state] {
        while (!state->stop && std::chrono::steady_clock::now() < state->deadline) {
            if (auto* app = dynamic_cast<GUI_App*>(wxApp::GetInstance())) {
                app->CallAfter([app, state] { start_when_ready(*app, state); });
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        state->result = 1;
        state->stop = true;
    });

    GUI_InitParams params;
    params.argc = static_cast<int>(gui_arguments.size());
    params.argv = gui_arguments.data();
    const int gui_result = GUI_Run(params);
    state->stop = true;
    installer.join();

    fs::current_path(original_directory);
    // The boost::log sink keeps log/debug_*.log.0 open until static
    // destruction, so on Windows this cannot delete everything; a throwing
    // remove_all would end a PASS run in std::terminate. Report instead.
    boost::system::error_code error;
    fs::remove_all(data_directory, error);
    if (error)
        std::cerr << "HARNESS WARNING data dir not fully removed: " << error.message() << " ("
                  << data_directory.string() << ")\n";
    if (state->result < 0)
        return gui_result == 0 ? 1 : gui_result;
    return state->result;
}
