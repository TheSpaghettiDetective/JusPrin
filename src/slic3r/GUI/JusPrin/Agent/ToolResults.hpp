#pragma once

#include "ProjectStateDocument.hpp"
#include "slic3r/GUI/JusPrin/Workspace/PrinterFactsStore.hpp"
#include "slic3r/GUI/JusPrin/Workspace/Workspace.hpp"
#include <nlohmann/json.hpp>

namespace Slic3r::GUI::JusPrin::Agent {
// Bounded canonical read results, shared by all adapters.
inline constexpr std::size_t kToolListLimit = 64;
inline constexpr std::size_t kToolLabelLimit = 256;
// Prose the agent writes for a person to read -- one plan decision -- rather than a label projected from Orca state.
inline constexpr std::size_t kToolTextLimit = 2048;
// Which sections of workspace_inspect a call asked for. Summary is what every
// caller got before sections existed, and what a caller that names none gets.
struct InspectSections
{
    bool summary{true};
    bool plan{false};
    bool slicing{false};
    bool printer{false};
    bool project{false};
    bool objects{false};
    bool activities{false};
};

nlohmann::json workspace_inspection(const Workspace::WorkspaceSnapshot& snapshot, InspectSections sections = {});
nlohmann::json plan_section_result(const PlanRecord& plan);
// The printer, filament and process presets and the active plate's type in
// force now, each left out when the workspace names none.
nlohmann::json setup_in_force(const Workspace::WorkspaceSnapshot& snapshot);
// `handle` names the slice_start call that started the run in flight, when the
// tool system started it; empty when the run is the person's or there is none.
// The key a person's printer facts are filed under: the machine the app is
// working with when there is one, otherwise the printer preset.
std::string printer_fact_key(const Workspace::ConfiguredPrinter& configured,
                             const std::vector<Workspace::PrinterDevice>& devices);
// Configured versus observed, the facts the person confirmed, and where they
// disagree. `facts` are the unexpired facts under printer_fact_key.
nlohmann::json printer_section_result(const Workspace::ConfiguredPrinter& configured,
                                      const std::vector<Workspace::PrinterDevice>& devices,
                                      const std::vector<Workspace::PrinterFact>& facts);
nlohmann::json printer_setup_preview_result(const Workspace::PrinterSetupPreview& preview, const nlohmann::json& mismatches,
                                            const Workspace::WorkspaceSnapshot& snapshot);
nlohmann::json setup_substitutions_result(const std::vector<Workspace::SetupSubstitution>& substitutions);
nlohmann::json setup_edits_result(const std::vector<Workspace::UnsavedEdits>& edits);
nlohmann::json added_filaments_result(const std::vector<std::string>& names);
nlohmann::json printer_device_result(const Workspace::PrinterDevice& device);

// Identity, saved state, the file's own description with its provenance,
// attachments, and backup state.
nlohmann::json project_section_result(const Workspace::WorkspaceSnapshot& snapshot, const Workspace::ProjectDetails& details);

// What Orca said while loading a file, each dialog with the answer JusPrin
// gave, and the whole report: the loads, those messages, what an opened
// project's file states, and the objects it loaded.
nlohmann::json orca_messages_result(const Workspace::LoadReport& report);
// The app's dialogs a tool call answered instead of showing, in the same
// shape: {"items": [...], "truncated": bool}.
nlohmann::json app_dialogs_result(const std::vector<Workspace::OrcaMessage>& messages);
nlohmann::json load_report_result(const Workspace::LoadReport& report);
// Keep the full report in the transcript and tool result; the opening turn
// receives the loader's outcomes plus only dialogs without a semantic label.

nlohmann::json objects_section_result(const std::vector<Workspace::ObjectDetails>& objects);
// One region record as the tools show it, with its status when known.
nlohmann::json region_result(const Workspace::RegionRecord& record, const Workspace::RegionStatus* status);
nlohmann::json object_analysis_result(Workspace::ObjectId id, const Workspace::ObjectAnalysis& analysis,
                                      const Workspace::WorkspaceSnapshot& snapshot);

// Why a plate's last slice did not succeed: whether OrcaSlicer refused it or
// the run failed, its rating, its words, and the setting and object it named.
// `full` adds the native check and the object's name, for slice_report.
nlohmann::json slice_failure_result(const Workspace::SliceFailure& failure, bool full = false);
// The calibration steps a plate's print applies when it slices.
nlohmann::json calibration_steps_result(const Workspace::CalibrationSteps& steps);


// What a plate's current slice warned about: how many warnings, and the first
// to read in OrcaSlicer's words with its setting and object. The same shape in
// the workspace block, a tool result's workspace and the slicing section.
nlohmann::json slice_warnings_result(const Workspace::SliceWarnings& warnings);
nlohmann::json slicing_section_result(const Workspace::WorkspaceSnapshot& snapshot, const std::string& handle);

// Which parts of a sliced plate's report a call asked for. Summary is what a
// caller that names none gets: the numbers anyone checking a print wants first.
struct SliceReportSections
{
    bool summary{true};
    bool findings{false};
    bool material{false};
    bool supports{false};
    bool seams{false};
    bool first_layer{false};
    bool islands{false};
};

nlohmann::json slice_report_result(const Workspace::SliceReport& report, Workspace::PlateId plate,
                                   const Workspace::WorkspaceSnapshot& snapshot, SliceReportSections sections);
nlohmann::json presets_list_result(const Workspace::PresetListResult& presets, const Workspace::WorkspaceSnapshot& snapshot);
// Each settings result echoes the scope it was for and the preset the
// settings belong to.
nlohmann::json settings_search_result(const Workspace::SettingsSearchResult&, Workspace::SettingsScope,
                                      const Workspace::WorkspaceSnapshot&);
nlohmann::json settings_read_result(const Workspace::SettingsReadResult&, Workspace::SettingsScope, const Workspace::WorkspaceSnapshot&);
nlohmann::json settings_preview_result(const Workspace::SettingsPreview&, Workspace::SettingsScope, const Workspace::WorkspaceSnapshot&);
nlohmann::json settings_apply_result(const Workspace::SettingsPreview&, Workspace::SettingsScope, const Workspace::WorkspaceSnapshot&,
                                     bool applied);
nlohmann::json setting_issue_result(const Workspace::SettingIssue&);
} // namespace Slic3r::GUI::JusPrin::Agent
