#pragma once

// Canonical, immutable definitions for every command accepted by the JusPrin
// tool coordinator. Adapters may project or filter these definitions, but do
// not get to redefine schemas or executor association.

#include "ToolExecution.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Slic3r::GUI::JusPrin::Agent {

enum class ToolExposure : std::uint8_t {
    None     = 0,
    InApp    = 1u << 0,
    Mcp      = 1u << 1,
    // The printer panel's own session. Deliberately outside InApp: the
    // project conversation has no printer panel to draw a card in.
    Printer  = 1u << 3
};

constexpr ToolExposure operator|(ToolExposure lhs, ToolExposure rhs)
{
    return static_cast<ToolExposure>(static_cast<std::uint8_t>(lhs) | static_cast<std::uint8_t>(rhs));
}

constexpr bool has_exposure(ToolExposure exposures, ToolExposure exposure)
{
    return (static_cast<std::uint8_t>(exposures) & static_cast<std::uint8_t>(exposure)) != 0;
}

// Availability is evaluated by an adapter from its own request context. It is
// deliberately not live project state: the registry and the advertised MCP
// catalog stay immutable for the process lifetime.
// SkillIndex: offered when the page sent at least one skill the model may
// read on its own (one with a description). Nothing is offered by the
// request's attachments: on Anthropic the tools open the request, so a list
// that changes between requests of a chat voids its whole prompt cache.
enum class ToolAvailability : std::uint8_t { Always, SkillIndex };

// Stable executor association. The registry locates behavior without storing
// workspace state or embedding Orca access in metadata lambdas.
enum class ToolHandler : std::uint8_t {
    WorkspaceInspect,
    SettingsSearch,
    SettingsGet,
    SettingsPreviewPatch,
    SettingsApplyPatch,
    SetupRecord,
    PresetsList,
    ObjectImport,
    ObjectImportFile,
    ProjectDeleteItems,
    PlateLayout,
    ObjectPlace,
    ObjectAnalyze,
    ObjectMarkRegion,
    ObjectDividePreview,
    ObjectDivide,
    ObjectMerge,
    ObjectRepair,
    ObjectAddShape,
    ViewRender,
    AttachmentRead,
    SliceInspect,
    ActivityCancel,
    ExportFile,
    PrinterSetupPreview,
    PrinterSetup,
    ProjectOpen,
    CalibrationGenerate,
    PrinterList,
    SliceStart,
    PrintDialogOpen,
    SliceReportRead,
    PrinterIdentify,
    PrinterAdd,
    PrinterChange,
    PrinterConnectionStatus,
    PrinterHostConnect,
    PrinterBambuConnect,
    IssueReportOpen,
    SkillRead
};

struct ToolDefinition
{
    std::string       name;
    std::string       title;
    std::string       description;
    nlohmann::json    input_schema;
    nlohmann::json    output_schema;
    ActionClass       action_class{ActionClass::ReadOnly};
    ToolExposure      exposure{ToolExposure::None};
    ToolAvailability  availability{ToolAvailability::Always};
    ToolHandler       handler{ToolHandler::WorkspaceInspect};
};

struct ToolValidationResult
{
    std::string              arguments_json;
    std::optional<ToolError> error;

    bool valid() const { return !error.has_value(); }
};

class ToolRegistry
{
public:
    static const ToolRegistry& instance();

    ToolRegistry(const ToolRegistry&) = delete;
    ToolRegistry& operator=(const ToolRegistry&) = delete;

    const std::vector<ToolDefinition>& definitions() const { return m_definitions; }
    const ToolDefinition* find(std::string_view name) const;
    std::vector<std::reference_wrapper<const ToolDefinition>> exposed(ToolExposure exposure) const;

    ToolValidationResult validate_call(const ToolDefinition& definition, const std::string& arguments_json) const;
    // A top-level list or set of the call with more entries than the tool
    // takes, as a sentence, when the refusal the model reads does not name
    // it; empty otherwise. Such a refusal is reported, so that a limit the
    // model keeps missing reaches us.
    std::string count_not_named(const ToolDefinition& definition, const std::string& arguments_json) const;
    bool validate_output(const ToolDefinition& definition, const nlohmann::json& result) const;
    ActivityTitle activity_title(const ToolDefinition& definition, const std::string& normalized_arguments_json) const;

private:
    ToolRegistry();

    const std::vector<ToolDefinition> m_definitions;
};

} // namespace Slic3r::GUI::JusPrin::Agent
