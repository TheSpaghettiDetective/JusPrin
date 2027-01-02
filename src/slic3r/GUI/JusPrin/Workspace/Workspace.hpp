#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "LoadFacts.hpp"

namespace Slic3r::GUI::JusPrin::Agent {
class ProjectPersistence;
}

namespace Slic3r::GUI::JusPrin::Workspace {

class ProjectSessionId
{
public:
    constexpr ProjectSessionId() = default;
    explicit constexpr ProjectSessionId(std::uint64_t value) : m_value(value) {}

    explicit constexpr operator bool() const { return m_value != 0; }
    constexpr std::uint64_t value() const { return m_value; }

    friend constexpr bool operator==(ProjectSessionId lhs, ProjectSessionId rhs) { return lhs.m_value == rhs.m_value; }
    friend constexpr bool operator!=(ProjectSessionId lhs, ProjectSessionId rhs) { return !(lhs == rhs); }
    friend constexpr bool operator<(ProjectSessionId lhs, ProjectSessionId rhs) { return lhs.m_value < rhs.m_value; }

private:
    std::uint64_t m_value{0};
};

// IDs are stable only inside one project session. Keeping the session in the
// value lets a command distinguish an unknown current-session ID from an ID
// invalidated by project replacement, even if Orca later reuses its raw ID.
template<class Tag> class ProjectScopedId
{
public:
    constexpr ProjectScopedId() = default;
    constexpr ProjectScopedId(ProjectSessionId session, std::uint64_t value) : m_session(session), m_value(value) {}

    explicit constexpr operator bool() const { return static_cast<bool>(m_session) && m_value != 0; }
    constexpr ProjectSessionId session() const { return m_session; }
    constexpr std::uint64_t value() const { return m_value; }

    friend constexpr bool operator==(ProjectScopedId lhs, ProjectScopedId rhs)
    {
        return lhs.m_session == rhs.m_session && lhs.m_value == rhs.m_value;
    }
    friend constexpr bool operator!=(ProjectScopedId lhs, ProjectScopedId rhs) { return !(lhs == rhs); }
    friend constexpr bool operator<(ProjectScopedId lhs, ProjectScopedId rhs)
    {
        return lhs.m_session < rhs.m_session || (lhs.m_session == rhs.m_session && lhs.m_value < rhs.m_value);
    }

private:
    ProjectSessionId m_session;
    std::uint64_t    m_value{0};
};

struct PlateIdTag;
struct ObjectIdTag;
using PlateId  = ProjectScopedId<PlateIdTag>;
using ObjectId = ProjectScopedId<ObjectIdTag>;

struct ObjectTransform
{
    std::array<double, 3> position{};
    std::array<double, 3> rotation{};
    std::array<double, 3> scale{{1.0, 1.0, 1.0}};

    friend bool operator==(const ObjectTransform& lhs, const ObjectTransform& rhs)
    {
        return lhs.position == rhs.position && lhs.rotation == rhs.rotation && lhs.scale == rhs.scale;
    }
};

struct WorkspaceObject
{
    ObjectId                    id;
    std::string                 name;
    std::vector<ObjectTransform> instances;
};

// Time and material for one plate's current slice. OrcaSlicer has no
// background slicing, so before the first Slice there is no honest number:
// the estimate is absent rather than zero, and consumers omit the row.
struct SliceEstimate
{
    std::uint32_t print_time_seconds{0};
    double        material_grams{0.0};
    // Material cost is filament price times grams, and the price lives in the
    // filament profile as a field most people never fill in. When it is unset
    // Orca reports zero, which is not a price -- has_cost says so, and
    // consumers drop the clause rather than printing a zero.
    double        material_cost{0.0};
    bool          has_cost{false};
    bool          has_time{false};
    bool          has_material{false};
};

// What the estimate on a plate is worth right now. The number itself is kept
// across all three: a slice in flight or invalidated does not make the last
// honest figure worthless, and blanking it kills the comparison the reader is
// usually making. Only "never sliced" has no estimate at all.
enum class EstimateStatus : std::uint8_t {
    Current,     // this plate holds the slice the estimate came from
    Recomputing, // a slice is running; the estimate is the one it will replace
    Stale        // something invalidated the slice; the estimate predates it
};

// Why the last slice asked of a plate did not succeed, recorded at the moment
// it happened and kept until that plate slices again (or a run on it starts).
enum class SliceFailureKind : std::uint8_t {
    Refused, // OrcaSlicer's check refused the plate and started nothing
    Failed   // the run started and stopped with an error
};

struct SliceFailure
{
    SliceFailureKind        kind{SliceFailureKind::Refused};
    std::string             severity; // as the print-issue list rates it: "blocker" or "warning"
    std::string             message;  // OrcaSlicer's words, unchanged
    std::string             setting;  // the setting key OrcaSlicer named, or empty
    std::string             code;     // the native check, or empty
    std::optional<ObjectId> object;   // the object OrcaSlicer named, when known
    std::string             object_name;
    // Advances with each new failure, across plates. The same failure
    // recorded again on the same plate keeps its number, so a reader can tell
    // a new failure from one it has already been told about.
    std::uint64_t           sequence{0};

    bool same_reason(const SliceFailure& other) const
    {
        return kind == other.kind && message == other.message && setting == other.setting && object == other.object;
    }
};

inline const char* slice_failure_kind_name(SliceFailureKind kind)
{
    return kind == SliceFailureKind::Refused ? "refused" : "failed";
}
// One warning OrcaSlicer reports for a plate it sliced, as the print-issue
// list holds it: OrcaSlicer's words unchanged, with the setting and object it
// named. Read by OrcaWorkspaceAdapter's slice-warnings reader.
struct SliceWarningFinding
{
    std::string   id;      // the print-issue id, stable across slices of the same project
    bool          critical{false};
    std::string   message;
    std::string   setting; // the setting key OrcaSlicer attached, or empty
    std::string   code;    // the native check or step, or empty
    std::uint64_t object{0}; // ModelObject id; 0 for the whole plate
    std::string   object_name;
    bool          ignored{false}; // the person chose not to be told about it
};

// The warnings of a plate's current slice: how many, and the one to read
// first. Absent when the slice reported none or the plate holds no current
// slice; slice_report has the full list.
struct SliceWarnings
{
    std::size_t             count{0};   // every warning, ignored ones included
    std::size_t             ignored{0}; // of those, the ones the person chose to ignore
    // The first to read: a critical one before the rest, one the person has
    // not ignored before one they have, else the order OrcaSlicer lists them.
    std::string             severity; // "critical" or "warning"
    std::string             message;  // OrcaSlicer's words, unchanged
    std::string             setting;
    std::string             code;
    std::optional<ObjectId> object;
    std::string             object_name;
    // Advances when a slice of this plate reports a warning the plate's last
    // record did not hold, across plates. A re-slice with the same warnings
    // keeps its number, so a reader can tell new warnings from ones it has
    // already been told about.
    std::uint64_t           sequence{0};
};

// The per-layer steps of an OrcaSlicer calibration test that a plate's print
// applies when it slices (Print::calib_params). Orca keeps them in memory
// only: a test saved and reopened has none, and Orca drops them whenever a
// file is loaded into the project. A flow test's tiles carry their own ratios
// and need none.
struct CalibrationSteps
{
    std::string test;   // temperature, pressure_advance, or other for Orca's other tests
    std::string method; // pressure advance: tower, line or pattern
    double      start{0}, end{0}, step{0};
};

struct WorkspacePlate
{
    PlateId                      id;
    std::string                  name;
    bool                         active{false};
    // True when this plate holds a currently valid slice result. Derived from
    // the authoritative plate state on every snapshot, never cached.
    bool                         sliced{false};
    std::vector<WorkspaceObject> objects;
    // The plate's estimate: current, being recomputed, or stale. Absent only
    // when this plate has never been sliced in this session.
    std::optional<SliceEstimate> estimate;
    EstimateStatus               estimate_status{EstimateStatus::Current};
    // Which of the user's actions invalidated the slice, when that is known.
    // Empty when it is not: the card would rather say nothing than guess.
    std::string                  invalidated_by;
    // Why the last slice asked of this plate did not succeed; absent once it
    // slices, and whenever nothing was refused or failed.
    std::optional<SliceFailure>  slice_failure;
    // What OrcaSlicer warned about in this plate's current slice.
    std::optional<SliceWarnings> slice_warnings;
    // The plate type it slices with, as OrcaSlicer's untranslated name
    // ("Textured PEI Plate"): its own choice, else the project's. Empty when
    // neither names one.
    std::string                  bed_type;
    std::optional<CalibrationSteps> calibration;
};

// One process setting whose value in force differs from the preset it came
// from. The list is how far the project has drifted from stock: its size is
// the setup card's "N settings changed", and its contents are what the All
// settings panel shows.
struct PresetDelta
{
    std::string key;         // config key, stable across languages
    std::string label;       // the setting's own UI label, already localized
    std::string preset;      // raw value the preset carries
    std::string value;       // raw value in force
    std::string preset_type; // process, filament, or printer
    std::string preset_name; // full selected preset name
    std::string display;     // formatted preset -> value change
    // Orca's settings-tab location. Empty when the search index does not
    // contain this setting in the current user mode.
    std::string page;
    std::string group;
};

// What the All settings panel can do to one of an object's customizations:
// clear its own value so the project's applies again, or remove the support
// blocker or enforcer it is. None for the rest (paint, a variable layer
// height, and a height range's own layer height and filament, which define
// the range).
enum class OwnSettingAction : std::uint8_t { None, UseProjectValue, Remove };

struct SetupLocalOverride
{
    std::string target;
    std::string kind;
    std::string key;
    std::string value;
    std::size_t object{0}; // index into AppliedSetup::objects
    std::string label;
    std::string display;
    OwnSettingAction action{OwnSettingAction::None};
};

struct AppliedSetup
{
    PlateId plate;
    std::size_t printable_objects{0};
    bool spiral_mode{false};
    bool variable_layer_height{false};
    // Names of the objects with a printable copy on the plate, in model order.
    std::vector<std::string> objects;
    std::vector<SetupLocalOverride> local_overrides;
};

enum class SelectionStatus : std::uint8_t { None, Objects, Unsupported };

// Compact project and machine setup facts for consumers (the Agent context)
// that must describe the workspace without reaching into Orca types. Values
// are read fresh from their authoritative owners at snapshot time.
struct WorkspaceSetup
{
    std::string project_name;
    bool        project_dirty{false};
    // Where the project was last opened from or saved to, UTF-8; empty for a
    // project that has never been saved.
    std::string project_path;
    std::string printer_preset;
    std::string filament_preset;
    std::string process_preset;
    bool        process_preset_dirty{false};
    // Any selected preset carries edits that are not saved.
    bool        presets_dirty{false};
    // The selected printer can be sent to: Bambu's send window lists a
    // printer for it, or a print host is set up for it
    // (Printers::selected_printer_has_connection). Without one
    // print_dialog_open refuses, and the slice can only be exported.
    bool        printer_connection{false};

    friend bool operator==(const WorkspaceSetup& lhs, const WorkspaceSetup& rhs)
    {
        return lhs.project_name == rhs.project_name && lhs.project_dirty == rhs.project_dirty &&
               lhs.presets_dirty == rhs.presets_dirty &&
               lhs.project_path == rhs.project_path && lhs.printer_preset == rhs.printer_preset && lhs.filament_preset == rhs.filament_preset &&
               lhs.process_preset == rhs.process_preset && lhs.process_preset_dirty == rhs.process_preset_dirty &&
               lhs.printer_connection == rhs.printer_connection;
    }
};

// What the slicer is doing right now. OrcaSlicer runs one background slicing
// process for the whole application, not one per plate, so "running" is a
// property of the workspace and the plate it is working on is a separate
// question. During a slice-all the plate moves as the run advances.
struct WorkspaceSlicing
{
    bool                   running{false};
    std::optional<PlateId> plate;
    // 0-100, or absent when the owner reports no figure.
    std::optional<int>     percent;
};

// An OrcaSlicer UI job (orient, arrange) the tool system started. The
// handle is the caller's; the state is what Orca's worker reported.
struct WorkspaceJob
{
    std::string           handle;
    std::string           kind;  // orient or arrange
    std::string           state; // running, finished, cancelled, or failed
    std::vector<ObjectId> not_placed; // arrange: objects no plate holds afterwards
};

inline constexpr std::size_t kJobLimit = 16;

struct WorkspaceSnapshot
{
    ProjectSessionId            session;
    std::uint64_t               revision{0};
    WorkspaceSetup              setup;
    std::vector<WorkspacePlate> plates;
    std::optional<PlateId>      active_plate;
    SelectionStatus             selection_status{SelectionStatus::None};
    std::vector<ObjectId>       selected_objects;
    bool                        can_undo{false};
    bool                        can_redo{false};
    // Empty when the process preset is untouched, which is also the state a
    // non-FFF printer reports.
    std::vector<PresetDelta>    preset_deltas;
    // Absent for a non-FFF printer or when no plate is selected.
    std::optional<AppliedSetup> applied_setup;
    // ISO 4217 code from the machine's regional settings, or empty when the OS
    // does not say. A cost is a bare number without it, so consumers drop the
    // money rather than denominate it in a guess.
    std::string                 currency;
    WorkspaceSlicing            slicing;
    std::vector<WorkspaceJob>   jobs; // oldest first
};

// Geometry facts about one object, as object_analyze reports them. Lengths
// are millimetres in the world frame of the object's first instance.
using Vec3 = std::array<double, 3>;

struct MeshPart
{
    std::uint64_t id{0};
    std::string   name;
    std::string   kind; // model, modifier, negative, enforcer, or blocker
    std::size_t   facets{0};
};

struct MeshFacts
{
    std::vector<MeshPart> part_list; // at most 16
    Vec3        size{};
    double      volume{0};
    std::size_t facets{0};
    std::size_t parts{0};
    int         open_edges{0};
    int         edges_fixed{0}, degenerate_facets{0}, facets_removed{0}, facets_reversed{0}, backwards_edges{0};
    std::string units_suspicion; // empty, "inches", or "meters": Orca's own load-time tests
};

// A flat face group or a hole found by Orca's Measure module. A handle names
// the feature at the revision it was computed at and expires after it.
struct FaceFeature
{
    std::string handle;
    double      area{0};
    Vec3        normal{}, center{};
    // The face's extent in its own plane, longer side first, so a person's
    // "the 25 by 6 mm face" can be found.
    std::array<double, 2> size{};
};

// The circular border of a flat face that the face does not cover: the
// mouth of a hole or pocket. `axis` is the face normal, pointing out of the
// material.
struct HoleFeature
{
    std::string handle;
    double      diameter{0};
    Vec3        center{}, axis{};
};

inline constexpr std::size_t kFeatureLimit = 32;

struct ObjectFeatures
{
    std::vector<FaceFeature> faces; // largest first
    std::vector<HoleFeature> holes; // largest first
    bool                     truncated{false};
};

struct InstanceFit
{
    std::size_t            instance{0};
    std::optional<PlateId> plate; // the plate that holds it entirely; absent when none does
    bool                   inside{false};
};

struct ObjectFit
{
    std::vector<InstanceFit> instances;
    std::vector<ObjectId>    overlaps;          // objects whose footprint crosses this one on its plate
    std::vector<ObjectId>    likely_duplicates; // same shape and size
    bool                     truncated{false};
};

struct FeatureMeasurement
{
    std::optional<double> distance;     // between the nearest points
    std::optional<double> plane_distance; // between parallel planes, extended
    std::optional<double> angle;        // degrees
    std::optional<Vec3>   delta;        // x, y, z components
};

// One way to stand the object: a direction to point up, or a face handle
// to put down.
struct OrientationCandidate
{
    std::optional<Vec3> up;
    std::string         face_down;
};

struct OrientationOption
{
    Vec3                     up{};
    double                   unprintability{0}; // Orca's orient cost; lower is better
    double                   overhang{0};       // weighted overhang area, as Orca counts it
    double                   bed_contact{0};    // mm2 touching the bed
    std::vector<std::string> faces_down;        // feature handles that would rest on the bed
};

inline constexpr std::size_t kOrientationLimit = 8;

struct AnalysisRequest
{
    bool mesh{false};
    bool features{false};
    bool fit{false};
    bool orientations{false};
    std::vector<OrientationCandidate> candidates; // empty: Orca's own candidates
    std::optional<std::pair<std::string, std::string>> measure;
};

struct ObjectAnalysis
{
    std::optional<MeshFacts>          mesh;
    std::optional<ObjectFeatures>     features;
    std::optional<ObjectFit>          fit;
    std::optional<FeatureMeasurement> measurement;
    std::optional<std::vector<OrientationOption>> orientations;
};

// One row of workspace_inspect's objects section.
struct ObjectDetails
{
    ObjectId             id;
    std::string          name;
    std::vector<PlateId> plates;
    std::size_t          instances{0}, parts{0}, modifiers{0}, negative_parts{0}, support_volumes{0};
    // Whether every copy prints: the object's own switch and each copy's.
    // plate_layout's enabled and the object list's switch set the copies'.
    bool                 printable{true};
    // The copies that print, out of instances.
    std::size_t          printable_instances{0};
    int                  extruder{0};
    Vec3                 size{};
    std::size_t          overrides{0};
};

struct InstanceIdTag;
struct VolumeIdTag;
// One copy of an object (an Orca ModelInstance) and one of its volumes.
using InstanceId = ProjectScopedId<InstanceIdTag>;
using VolumeId   = ProjectScopedId<VolumeIdTag>;

enum class VolumeRole : std::uint8_t { Part, Modifier, NegativePart, SupportEnforcer, SupportBlocker };

// What Orca's mesh check says about one mesh. A mesh with remaining errors
// cannot be printed as modelled; one Orca already repaired still warrants a
// look. Both are problems with the model, not choices the person made.
struct MeshProblem
{
    std::size_t open_edges{0};
    std::size_t repaired_errors{0};

    bool any() const { return open_edges != 0 || repaired_errors != 0; }
    friend bool operator==(const MeshProblem& lhs, const MeshProblem& rhs)
    {
        return lhs.open_edges == rhs.open_edges && lhs.repaired_errors == rhs.repaired_errors;
    }
};

// What the person chose to do to an object beyond placing it. Each flag is
// read from the Orca state that owns it; none is inferred from a label.
struct ObjectCustomization
{
    bool support_painting{false};
    bool seam_painting{false};
    bool color_painting{false};
    bool fuzzy_skin_painting{false};
    bool variable_layer_height{false};
    // Per-object setting overrides in Orca's ModelConfig.
    std::size_t setting_overrides{0};

    // Whether an OrcaSlicer tool made this customization, as opposed to per-object
    // settings, which the shell has no tool to open.
    bool has_tool() const
    {
        return support_painting || seam_painting || color_painting || fuzzy_skin_painting || variable_layer_height;
    }

    bool any() const
    {
        return support_painting || seam_painting || color_painting || fuzzy_skin_painting || variable_layer_height ||
               setting_overrides != 0;
    }
    friend bool operator==(const ObjectCustomization& lhs, const ObjectCustomization& rhs)
    {
        return lhs.support_painting == rhs.support_painting && lhs.seam_painting == rhs.seam_painting &&
               lhs.color_painting == rhs.color_painting && lhs.fuzzy_skin_painting == rhs.fuzzy_skin_painting &&
               lhs.variable_layer_height == rhs.variable_layer_height && lhs.setting_overrides == rhs.setting_overrides;
    }
};

struct OutlineVolume
{
    VolumeId    id;
    std::string name;
    VolumeRole  role{VolumeRole::Part};
    MeshProblem mesh;
    // The volume's own filament override, 1-based as Orca stores it.
    std::optional<int> extruder;
};

struct OutlineCopy
{
    InstanceId id;
    // The copy's own switch: false means it is in the project and will not print.
    bool       printable{true};
    // Absent when no plate holds the copy. Membership comes from Orca's
    // PartPlateList, never from where the copy sits.
    std::optional<PlateId> plate;
};

struct OutlineObject
{
    ObjectId                   id;
    std::string                name;
    // The object's own switch, applied on top of each copy's.
    bool                       printable{true};
    std::vector<OutlineCopy>   copies;
    // Every volume, in Orca's order. Consumers show children only when a
    // volume other than the single model part exists.
    std::vector<OutlineVolume> volumes;
    // The filament slot the object is assigned to, 1-based as Orca stores it.
    // Orca assigns the first slot when an object is loaded, so a value is not
    // by itself a choice the person made.
    std::optional<int>         extruder;
    MeshProblem                mesh;
    ObjectCustomization        customization;
};

struct OutlinePlate
{
    PlateId     id;
    std::string name;
    bool        active{false};
    bool        sliced{false};
    bool        locked{false};
    // The plate carries its own settings (bed type, print sequence, or other
    // plate-level overrides) instead of the project's.
    bool        custom_settings{false};
};

// The project as the Plates pane lists it. Copies carry their plate, so a
// plate's contents are always a grouping of one list and cannot disagree with
// the off-plate group.
struct ProjectOutline
{
    ProjectSessionId           session;
    std::vector<OutlinePlate>  plates;
    std::vector<OutlineObject> objects;
    // Number of filaments the project prints with; more than one is a
    // multi-material job.
    std::size_t                filament_count{1};
    // Each filament slot's colour, "#RRGGBB", in slot order; may be shorter than
    // filament_count when a profile names fewer.
    std::vector<std::string>   filament_colours;
    // Orca's own condition for the toolbar's Add plate: false while a slice runs
    // or when the project holds as many plates as Orca allows.
    bool                       can_add_plate{true};
    // Exactly what Orca has selected below the object level. Whole-object
    // selection stays in WorkspaceSnapshot.
    std::vector<InstanceId>    selected_copies;
    std::vector<VolumeId>      selected_volumes;
};

// What a plate's overflow menu can do. Each runs Orca's own plate command, the
// one its plate icons run, so undo, validation and dialogs are Orca's.
enum class PlateAction : std::uint8_t {
    Rename,
    Arrange,
    AutoOrient,
    ToggleLock, // Lock when unlocked, Unlock when locked
    Settings,
    MoveToFront,
    FilamentGrouping,
    Delete
};

// What an object's overflow menu can run through OrcaSlicer's own object
// commands. Renaming and deleting have workspace commands of their own.
//   Quantity         OrcaSlicer's copies dialog
//   TogglePrintable  the object list's printable switch, applied to every copy
//   Filament         move the object to another filament slot
//   Repair           the object list's mesh repair
//   Split            split into separate objects
//   SplitToParts     split one mesh into Orca model parts
enum class ObjectAction : std::uint8_t { Quantity, TogglePrintable, Filament, Repair, Split, SplitToParts };

// The OrcaSlicer tools that make an object customized, each opened on one
// object the way OrcaSlicer's own toolbar opens it.
enum class CustomizationTool : std::uint8_t { SupportPainting, SeamPainting, ColorPainting, FuzzySkinPainting, VariableLayerHeight };

// Place one object instance for printing. Every facet is optional; the
// adapter applies them in a fixed order -- units, scale, mirror, rotation,
// position, drop -- under one undo step, then starts auto-orient, which runs
// as Orca's own job.
struct PlacementRequest
{
    std::size_t                          instance{0};
    std::string                          units_fix;   // "", "inches", or "meters"
    std::optional<Vec3>                  scale;       // factors
    std::optional<std::pair<int, double>> scale_to;   // axis 0-2, size in mm; uniform
    std::string                          mirror_axis; // "", "x", "y", or "z"
    std::string                          face_down;   // a face handle from object_analyze
    std::optional<Vec3>                  rotate;      // degrees about the world axes, x then y then z
    std::optional<std::array<double, 2>> position;    // the instance's x, y on the bed
    bool                                 drop_to_bed{false};
    bool                                 auto_orient{false};
};

// Lay out the job: per-object rows, per-plate rows (a row without an id
// adds a plate), and an optional arrange that runs as Orca's own job.
struct LayoutObject
{
    ObjectId                   id;
    std::optional<bool>        enabled;
    std::optional<std::size_t> quantity;
    std::optional<PlateId>     plate;
    std::optional<std::string> name;
    std::optional<int>         extruder;
};

struct LayoutPlate
{
    std::optional<PlateId>     id;
    std::optional<std::string> name;
    std::optional<std::string> bed_type; // untranslated plate name
};

struct LayoutArrange
{
    std::optional<PlateId> plate; // absent: every unlocked plate
    std::optional<double>  spacing;
    std::optional<bool>    rotation;
};

struct LayoutRequest
{
    std::vector<LayoutObject>    objects;
    std::vector<LayoutPlate>     plates;
    std::optional<LayoutArrange> arrange;
};

struct LayoutResult
{
    std::vector<PlateId> added_plates;
    bool                 arranging{false};
};

// What a placement left: the object may be a new one (units conversion
// replaces it), and auto-orient is still running under the job handle.
struct PlacementResult
{
    ObjectId        object;
    ObjectTransform transform;
    Vec3            size{};
    bool            orienting{false};
};

// What the selected presets say the hardware is. The plate type is the
// untranslated name Orca stores, so it compares with what a person states.
struct ConfiguredFilament
{
    std::string preset;
    std::string material;
    std::string colour; // the slot's "#RRGGBB"; empty when the app picks it
};

struct ConfiguredPrinter
{
    std::string                     preset;
    std::string                     model; // the device model id a matching printer reports
    std::vector<double>             nozzle_diameters;
    std::string                     plate_type;
    std::vector<ConfiguredFilament> filaments;
};

// Establish the hardware for a job. Every field is optional; what is left
// out stays as it is unless a change it depends on forces Orca to replace it,
// which the preview reports as a substitution.
struct PrinterSetupRequest
{
    std::optional<std::string>              printer_preset; // canonical preset names
    std::optional<std::string>              plate_type;     // untranslated plate name
    std::optional<std::string>              process_preset;
    std::optional<std::vector<std::string>> filament_presets; // from the first slot
    // "#RRGGBB" from the first slot; an empty one leaves that slot's colour.
    std::optional<std::vector<std::string>> filament_colours;

    bool empty() const { return !printer_preset && !plate_type && !process_preset && !filament_presets && !filament_colours; }
};

struct SetupIssue
{
    std::string code, message;
};

// kind: printer, plate, process, or filament.
struct SetupSubstitution
{
    std::string kind, from, reason;
};

struct UnsavedEdits
{
    std::string kind, preset;
    std::size_t count{0};
};

struct PrinterSetupPreview
{
    bool                           valid{false};
    std::vector<SetupIssue>        issues;
    ConfiguredPrinter              resulting;
    std::string                    process_preset;
    // What Orca replaces on its own; `resulting` still names the current
    // preset there, because which one Orca picks is its own scoring.
    std::vector<SetupSubstitution> substitutions;
    std::vector<UnsavedEdits>      unsaved_edits;
    // Filament presets the setup selects that are not in the person's
    // filament list yet; applying it adds them there.
    std::vector<std::string>       added_filaments;
    // Slots the setup adds to the project for filaments or colours past its
    // last slot, as the filament menu's Add another filament does.
    std::size_t                    added_slots{0};
};

// What the project file says about itself, as OrcaSlicer's Project panel
// shows it, and the files packed beside the model. Every text field is the
// file's own words; nothing here is inferred.
struct ProjectAttachment
{
    std::string   id;     // path inside the attachments folder, '/'-separated
    std::string   folder; // Orca's category folder, such as "Model Pictures"
    std::uint64_t bytes{0};
};

struct ProjectDetails
{
    std::string title, designer, description, license, copyright, origin;
    std::string profile_title, profile_description;
    std::vector<ProjectAttachment> attachments; // sorted by id, at most kAttachmentLimit
    bool attachments_truncated{false};
    // False when edits since the last automatic backup would be lost in a crash.
    bool backup_current{true};
};

inline constexpr std::size_t kAttachmentLimit = 64;

// Replace the open project: a project file, a model file as a new project,
// or an empty project. What Orca says on the way comes back in the load
// report, each dialog answered with the choice that changes least.
enum class UnitChoice : std::uint8_t { Keep, Inches };

struct ProjectOpenRequest
{
    std::string path; // absolute, UTF-8; empty with new_project
    bool        new_project{false};
    std::string name; // new_project: the new project's name; empty is Orca's Untitled
    bool        load_project_settings{true};
    UnitChoice  units{UnitChoice::Keep};
};

// Add the objects of a model file to the open project.
struct ImportRequest
{
    std::string            path; // absolute, UTF-8
    std::optional<PlateId> plate;
    UnitChoice             units{UnitChoice::Keep};
};

// One Orca dialog that JusPrin answered instead of showing, as read from
// the dialog window: its words are Orca's, in the interface language, and
// are passed on, never matched.
struct OrcaMessage
{
    std::string              title;
    std::string              text;
    std::vector<std::string> buttons; // of "ok", "yes", "no", "cancel"
    std::string              answer;  // one of the same
    // False for a dialog with none of those buttons, which JusPrin cancelled
    // without knowing what it asked.
    bool                     recognized{true};
    std::string              source{"dialog"}; // a dialog, notification or error; never its severity
};

// One run of Orca's file loading, the function every open and import goes
// through.
struct FileLoadRecord
{
    std::vector<std::string> files; // UTF-8
    // The load requested the file's settings. Orca can still choose to load
    // geometry only, so this is not proof that those settings were applied.
    bool                     with_settings{false};
    std::vector<OrcaMessage> messages;
    bool                     settings_applied{false};
};

struct LoadSelectedSetup
{
    std::string printer_preset;
    std::string filament_preset;
    std::string process_preset;
    std::string printer_origin;
    std::string filament_origin;
    std::string process_origin;
    std::string material_type;
};

struct LoadSetupPrinter
{
    std::string name;  // the person's saved printer name
    std::string model; // the model its saved preset names
    double      nozzle_mm{0.};
    BedSize     bed;   // the printable area's bounding box and printable height
};

// What the app checked about one loaded object, for the Agent's first
// message: whether it can print where it is, on what, and whether the model
// is sound. Report-only; workspace_inspect's rows stay as they are.
struct LoadedObjectFacts
{
    ObjectId                 id;
    bool                     placed_on_bed{true};      // every copy wholly on a plate, clear of excluded areas
    bool                     fits_selected_bed{true};  // its size fits the selected printer's bed somewhere
    std::vector<std::string> fits_setup_printers;      // the set-up printers whose beds its size fits
    std::size_t              triangles{0};
    std::size_t              shells{0};                // separate pieces in its mesh
    std::size_t              open_edges{0};
    std::size_t              repaired_errors{0};
    std::string              units_suspicion;          // "inches" or "meters" when Orca's unit checks say so
    std::vector<std::string> customizations;           // painting, layer heights and ranges it already carries
};

// What JusPrin knows once a file has been opened or imported: what Orca said
// while loading it, what the file itself states, and what it loaded.
struct LoadReport
{
    bool                        started_by_agent{false};
    bool                        project_opened{false}; // the project was replaced
    std::string                 project_path;          // after the load
    std::string                 ui_language;           // interface language for the Agent's reply
    std::vector<FileLoadRecord> loads;
    LoadSelectedSetup           selected_setup_before;
    LoadSelectedSetup           selected_setup_after;
    std::vector<LoadSetupPrinter> setup_printers;
    BedSize                     selected_bed; // the selected printer's, after the load
    std::string                 connected_printer; // only when fresh device data confirms a connection
    ProjectDetails              details;               // filled when project_opened
    std::vector<ObjectDetails>  objects;               // what loaded, at most kReportedObjectLimit
    bool                        objects_truncated{false};
    std::vector<LoadedObjectFacts> object_facts; // one per reported object
    std::vector<LoadedFileFacts> file_facts;     // one per loaded 3MF that states anything

    bool has_messages() const
    {
        for (const FileLoadRecord& load : loads)
            if (!load.messages.empty())
                return true;
        return false;
    }
};

// One of OrcaSlicer's calibration tests, generated as a project of its own:
// Orca's generators replace the open project and edit the project-wide
// presets, so a test cannot live on a plate of another project. The
// parameters are the ones Orca's own dialogs take.
enum class CalibrationTest : std::uint8_t { Temperature, Flow, PressureAdvance };
enum class PressureAdvanceMethod : std::uint8_t { Tower, Line, Pattern };

struct CalibrationRequest
{
    CalibrationTest       test{CalibrationTest::Temperature};
    // Temperature: start is the bottom block's, the hotter one. Pressure
    // advance: unset takes the dialog's defaults for the method and extruder.
    std::optional<double> start, end, step;
    PressureAdvanceMethod method{PressureAdvanceMethod::Tower};
    bool                  bowden{false};
    int                   flow_pass{1};
    bool                  flow_linear{true}; // Orca's "YOLO" tests
};

// The tower's blocks are labelled in 5 °C steps and the G-code rounds each
// layer's temperature to one (GCode::interpolate_value_across_layers).
inline constexpr int kTemperatureTowerStep = 5;

// The values Orca's pressure-advance dialog fills in for whatever the request
// leaves unset (PA_Calibration_Dlg::reset_params).
inline CalibrationRequest with_dialog_defaults(CalibrationRequest request)
{
    if (request.test != CalibrationTest::PressureAdvance)
        return request;
    const bool pattern = request.method == PressureAdvanceMethod::Pattern;
    if (!request.start) request.start = 0.;
    if (!request.end) request.end = request.bowden ? 1. : pattern ? 0.08 : 0.1;
    if (!request.step) request.step = request.bowden ? (pattern ? 0.05 : 0.02) : (pattern ? 0.005 : 0.002);
    return request;
}

// Why Orca's dialog would refuse these values, in its terms; empty when it
// would start the test. The caller checks this before the open project is
// released, so a refused test closes nothing.
inline std::string calibration_request_problem(const CalibrationRequest& request)
{
    switch (request.test) {
    case CalibrationTest::Temperature: {
        // Temp_Calibration_Dlg::on_start, plus the tower's own 5 °C blocks:
        // a range off them prints labels that do not match the temperatures.
        if (!request.start || !request.end || request.step)
            return "The temperature test takes start and end, in °C; its blocks are 5 °C apart.";
        const double start = *request.start, end = *request.end;
        if (start > 500 || end < 155 || end > start - kTemperatureTowerStep)
            return "Start must be at most 500 °C, end at least 155 °C, and start at least 5 °C hotter than end.";
        if (std::fmod(start, kTemperatureTowerStep) != 0. || std::fmod(end, kTemperatureTowerStep) != 0.)
            return "The tower's blocks are 5 °C apart: give start and end as multiples of 5.";
        return {};
    }
    case CalibrationTest::PressureAdvance: {
        // PA_Calibration_Dlg::on_start.
        const CalibrationRequest filled = with_dialog_defaults(request);
        if (*filled.start < 0. || *filled.step < 0.001 || *filled.end < *filled.start + *filled.step)
            return "Start must be at least 0, step at least 0.001, and end at least start plus step.";
        return {};
    }
    case CalibrationTest::Flow:
        if (request.start || request.end || request.step)
            return "The flow test takes pass and linear, not a range.";
        if (request.flow_pass != 1 && request.flow_pass != 2)
            return "The flow test has pass 1 and pass 2.";
        return {};
    }
    throw std::logic_error("calibration test has no dialog rules");
}

// What the generator made, read back from Orca rather than restated from the
// request: the test's range is what the plate's print will apply per layer.
struct CalibrationResult
{
    std::string           project_name;
    PlateId               plate;
    std::vector<ObjectId> objects;
    std::vector<std::string> object_names; // one per object; the flow tiles are named for their change
    std::optional<double> start, end, step; // absent for flow, whose tiles carry their own ratios
    std::vector<OrcaMessage> messages;      // what Orca said while generating, answered least-change
};

inline constexpr std::size_t kReportedObjectLimit = 32;

// One thing to delete: an object, a part or an instance of one, or a plate.
struct DeleteItem
{
    enum class Kind : std::uint8_t { Object, Part, Instance, Plate };
    Kind          kind{Kind::Object};
    ObjectId      object;
    std::uint64_t part{0};
    std::size_t   instance{0};
    PlateId       plate;
};

// A rendered picture of one plate as the prepare view shows it.
struct RenderRequest
{
    std::optional<PlateId> plate;              // the active plate when absent
    std::string            view{"iso"};        // iso, front, rear, left, right, top, bottom, top_front, plate
    int                    width{1024};
    int                    height{768};
};

struct RenderedImage
{
    PlateId     plate;
    std::string view;
    int         width{0};
    int         height{0};
    std::string png; // the encoded bytes
};

// One project attachment, read: an image as its bytes, text as text, and
// anything else as what it is.
struct AttachmentContent
{
    std::string   id;
    std::string   folder;
    std::string   mime_type;
    std::uint64_t bytes{0};    // the file's size
    std::string   kind;        // image, text, or other
    std::string   data;        // image: encoded bytes (re-encoded when larger than the caps); text: the text
    int           width{0};
    int           height{0};
    bool          truncated{false};
};

// Expert detail of a sliced plate: its layers, or its G-code text.
struct SliceInspectRequest
{
    enum class View : std::uint8_t { Layers, Gcode, Settings };
    PlateId     plate;
    View        view{View::Layers};
    std::size_t first{0}; // layer index, or 0-based line number
    std::size_t count{100};
    std::string file;     // UTF-8 path of a G-code file to read instead of the plate's slice
};

struct SliceLayer
{
    std::size_t              index{0};
    double                   z{0};
    double                   height{0};
    double                   seconds{0};
    std::vector<std::string> roles;
    double                   speed_min{0}, speed_max{0};       // mm/s, extrusion moves
    double                   fan_min{0}, fan_max{0};           // percent
    double                   temperature_min{0}, temperature_max{0};
    double                   flow_min{0}, flow_max{0};         // mm3/s
    std::vector<std::string> events; // pause, color_change, filament_change, custom_gcode
};

// A setting whose value in a G-code's own settings block is not the project's.
struct SettingDifference
{
    std::string key, file, project;
};

struct SliceInspection
{
    bool                    valid{false};
    std::string             reason; // why a file could not be read this way
    std::size_t             layer_count{0};
    std::vector<SliceLayer> layers;
    std::string             gcode;
    std::size_t             first_line{0};
    std::vector<SettingDifference> settings;
    std::vector<std::pair<std::string, std::string>> main_settings; // the file's values, whether or not they differ
    std::vector<std::string>       long_settings; // differ too, but are too long to show
    std::optional<std::size_t> next; // where the next call starts, absent at the end
};

// What export_file writes.
struct ExportRequest
{
    std::string              kind;   // gcode, sliced_3mf, project_3mf, stl, presets
    std::string              path;   // absolute, UTF-8; a folder for presets
    std::optional<PlateId>   plate;  // gcode, sliced_3mf, stl: the active plate when absent
    std::vector<ObjectId>    objects; // stl: these objects instead of the plate's
    bool                     overwrite{false};
};

struct ExportResult
{
    std::vector<std::string> files;
    std::uint64_t            bytes{0};
};

// Dividing an object: by a plane given in the world frame as the object
// stands now, the side its normal points to being the upper piece; or into
// its separate shells, as objects or as parts of the same object.
struct DivideRequest
{
    enum class Mode : std::uint8_t { Plane, Shells };
    Mode mode{Mode::Plane};
    Vec3 point{0, 0, 0};
    Vec3 normal{0, 0, 1};
    bool keep_upper{true};
    bool keep_lower{true};
    bool as_parts{false};
};

struct DividedPiece
{
    std::optional<ObjectId> object; // set once the divide has happened
    std::string             name;
    double                  volume{0};
    Vec3                    size{0, 0, 0};
    Vec3                    center{0, 0, 0};
    // Downward faces steeper than the support threshold, as the piece lies
    // on the bed: an estimate of what needs support, not a slice.
    double                  overhang_area{0};
};

struct DivideResult
{
    std::vector<DividedPiece> pieces;
    double                    overhang_area_before{0};
};

struct RepairResult
{
    bool        changed{false};
    std::size_t open_edges_before{0}, open_edges_after{0};
    std::size_t facets_before{0}, facets_after{0};
    std::size_t parts_before{0}, parts_after{0};
    double      volume_before{0}, volume_after{0};
};

// Regions: what a part of an object means ("a precision hole", "the face
// people see"), kept by JusPrin, and the Orca artifacts generated from it --
// support enforcers and blockers, modifier volumes, seam and support paint,
// object overrides. The record is JusPrin's; the artifacts are Orca's and in
// its undo stack, so either can outlive the other.
//
// Geometry is kept in the mesh frame of one model part of the object, which
// no placement changes, so a region stays bound while the object is moved,
// turned or scaled, and only a change to the mesh itself can unbind it.
struct RegionGeometry
{
    // face, hole, box, cylinder, direction, or object (the whole object).
    std::string type;
    // A request's face or hole handle; not stored.
    std::string handle;
    Vec3        center{0, 0, 0};
    // A face's outward normal, a hole's or cylinder's axis, a direction.
    Vec3        normal{0, 0, 0};
    Vec3        size{0, 0, 0};       // box
    double      area{0};             // face
    double      diameter{0};         // hole, cylinder
    double      length{0};           // hole depth, cylinder length
    double      tolerance_degrees{0}; // direction
};

struct RegionArtifact
{
    // volume (target: support_blocker, support_enforcer, modifier), paint
    // (target: support, seam, color; state: enforcer, blocker, or the
    // extruder), or override (target: the key; state: the value).
    std::string      type;
    std::string      target;
    std::string      state;
    std::string      name;       // a volume's name, how it is found again
    std::size_t      part{0};    // paint: the model part painted
    std::vector<int> facets;     // paint: that part's facet indices
};

constexpr std::size_t kRegionLimit = 32;

struct RegionRecord
{
    std::string id; // r1, r2, ...
    std::string kind;
    std::string label;
    // The object it belongs to: its id in the session that wrote it, its name,
    // and the facet count of each model part, which is how it is found again
    // in a later session, whose ids are new.
    std::uint64_t              session{0};
    std::uint64_t              object{0};
    std::string                object_name;
    std::vector<std::size_t>   part_facets;
    std::size_t                part{0}; // the model part whose mesh frame holds the geometry
    RegionGeometry             geometry;
    std::map<std::string, std::string> settings;
    int                        extruder{0};
    std::vector<RegionArtifact> artifacts;
    std::string                provenance{"user_confirmed"};
    std::uint64_t              seq{0};
    std::string                updated_at;
};

// One row of object_mark_region. A row naming an existing region replaces it;
// with nothing else it regenerates that region's artifacts as stored.
struct RegionRequest
{
    std::string                        region_id;
    std::optional<ObjectId>            object;
    std::string                        kind;
    std::optional<RegionGeometry>      geometry;
    std::map<std::string, std::string> settings;
    int                                extruder{0};
};

struct RegionStatus
{
    RegionRecord            record;
    std::optional<ObjectId> object;            // absent when no object matches any more
    bool                    binding_lost{false};
    bool                    artifacts_missing{false};
};

// A shape added to an object as one of its parts: a solid part, or a negative
// part, which takes its space out of the solid parts (a hole, an engraving).
// It is a box or a cylinder in millimetres in the world frame as the object
// stands now, as a region's box or cylinder is given.
struct ShapeRequest
{
    std::string    type;  // part or negative_part
    RegionGeometry shape; // box or cylinder
};

struct AddedPart
{
    std::uint64_t id{0}; // the part's id, as object_analyze lists it and project_delete_items takes it
    std::string   type;  // part or negative_part
    std::string   label; // what was added, in English: "5 x 20 mm cylinder"
};

constexpr std::size_t kShapeLimit = 16;

// The three preset families a print is chosen from. SLA has no place here
// until the product has one.
enum class PresetKind : std::uint8_t { Printer, Filament, Process };

// One preset as Orca currently sees it. `compatible` is Orca's own cached
// verdict, never re-derived: deriving it writes to the preset's config and
// can change the selection.
struct PresetEntry
{
    std::string name;   // canonical, what a selection takes
    std::string label;  // the alias Orca shows, when it has one
    std::string vendor; // the profile bundle it shipped in; empty for a user preset
    bool        system{false};
    bool        selected{false};
    bool        compatible{true};
    // False for a filament the app ships for this printer that is not in the
    // person's filament list yet; choosing it in a setup adds it there.
    bool        set_up{true};
};

struct PresetQuery
{
    PresetKind  kind{PresetKind::Process};
    std::string text;
    bool        compatible_only{true};
    std::size_t limit{25};
    std::string cursor;
};

struct PresetListResult
{
    std::vector<PresetEntry> items;
    std::string              next_cursor;
    std::size_t              total{0};
    bool                     truncated{false};
};

// A physical printer this application knows about, as it last reported itself.
// Fields it has not reported are absent rather than guessed: a nozzle of zero
// would be a claim, and this is a record of what was heard.
struct PrinterDevice
{
    std::string id;
    std::string name;
    std::string model;
    std::string connection; // lan, cloud, or empty when it has not said
    // offline, idle, printing, or, from a print host, paused, key_refused (the
    // host refused the app's key) or klipper_stopped (Moonraker answers and
    // Klipper does not) -- what this application can observe, not a claim
    // about the machine. Empty when what it observes does not say: a print
    // host that answers without saying what its printer is doing.
    std::string activity{"offline"};
    // Klipper's own words about that state, as it gave them: why it stopped,
    // or its message for a print. Empty when it gave none.
    std::string klipper_message;
    // The app's own sentence for an activity whose word does not say what the
    // person does next, such as key_refused. Empty otherwise.
    std::string message;
    std::optional<double>    nozzle_diameter;
    std::vector<std::string> materials;
    // The filament type of each entry in `materials`, such as PLA; empty
    // where the device did not say.
    std::vector<std::string> material_types;
    // The colour of each entry in `materials`, "#RRGGBB"; empty where the
    // device did not say.
    std::vector<std::string> material_colours;
    // The machine the app is working with.
    bool                     selected{false};
    std::optional<int>       progress_percent;
    std::string              job;
    std::optional<double>    nozzle_temperature;
    std::optional<double>    bed_temperature;
    // Milliseconds since the epoch, absent when the device has never reported.
    std::optional<std::int64_t> observed_at_ms;
    // Whether `model` is what the printer said it is. Only Bambu Lab printers
    // say; any other's model is the app's copy of a preset's.
    bool model_reported{false};
};

// One filament's share of a sliced plate. Lengths and weights are derived the
// way Orca's own preview derives them -- volume per filament times that
// filament's diameter and density -- so a report can never disagree with the
// number on screen.
struct SliceFilamentUse
{
    std::size_t extruder{0};
    double      length_mm{0.0};
    double      grams{0.0};
    double      cost{0.0};
    bool        has_cost{false};
    // Volumes that are not part of the model: purge between filaments and the
    // prime tower. Absent in Orca means zero here.
    double      flushed_mm3{0.0};
    double      tower_mm3{0.0};
    double      support_mm3{0.0};
};

// Something Orca says about this slice. `code` is a stable sentinel where Orca
// has one and empty where the warning is only prose; `object` names the object
// it belongs to and is empty for a warning about the whole plate.
struct SliceFinding
{
    std::string code;
    std::string message;
    bool        critical{false};
    std::string object;
    std::string applies_when; // empty, or "timelapse": only a print that records one
};

// Support printed where it should not be: inside a region kept free of
// support, or inside a hole found in the mesh.
struct SupportContact
{
    std::optional<ObjectId> object;
    std::string             object_name;
    std::string             region_id; // empty for a hole no region names
    std::string             target;    // how the report names it
    double                  area{0};   // mm2 of support inside it, summed over its layers
    std::size_t             layers{0};
    Vec3                    at{0, 0, 0}; // world centre of what it entered
};

struct SliceSupports
{
    bool                        generated{false};
    std::size_t                 layers{0};  // the most any one object has
    std::vector<SupportContact> contacts;
    bool                        truncated{false};
    std::size_t                 objects{0}; // objects the slice gave support
};

// How many seams landed on a region that asks for or forbids them.
struct SeamPlacement
{
    std::string region_id;
    std::string kind;
    std::string object_name;
    std::size_t seams{0};
};

struct SliceSeams
{
    std::size_t                count{0};
    std::vector<SeamPlacement> regions;
};

struct FirstLayerObject
{
    std::optional<ObjectId> object;
    std::string             object_name;
    double                  contact_area{0}; // mm2 on the bed, all copies
    bool                    brim{false};
};

struct SliceFirstLayer
{
    double                        height{0};
    std::vector<FirstLayerObject> objects;
};

// A slice with nothing of the object below it: printed in the air unless
// support holds it.
struct SliceIsland
{
    std::optional<ObjectId> object;
    std::string             object_name;
    double                  z{0};
    double                  area{0};
    bool                    supported{false};
    Vec3                    at{0, 0, 0};
};

struct SliceIslands
{
    std::vector<SliceIsland> items;
    bool                     truncated{false};
};

// Which of the slice checks a report computes, and the regions to check
// against. The summary, findings and material sections are always read.
struct SliceReportRequest
{
    bool                      supports{false};
    bool                      seams{false};
    bool                      first_layer{false};
    bool                      islands{false};
    std::vector<RegionRecord> regions;
};

// What a sliced plate can say about itself. Absent sections are absent, not
// zero: a report for a plate that has never been sliced says so and stops.
struct SliceReport
{
    bool          valid{false};
    std::uint32_t print_time_seconds{0};
    std::uint32_t prepare_time_seconds{0};
    double        total_grams{0.0};
    double        total_cost{0.0};
    bool          has_cost{false};
    std::vector<SliceFilamentUse> filaments;
    std::uint32_t filament_changes{0};
    std::uint32_t extruder_changes{0};
    std::vector<SliceFinding> findings;
    // Orca's own words for two paths that cross, when it found any.
    std::string   conflict;
    // A toolpath outside the printable area. Recomputed from the build volume
    // rather than read from the result, whose flag is only ever set by a 3mf.
    bool          toolpath_outside{false};
    // OrcaSlicer's own check refuses to print this slice. It allows a path
    // 2 mm past the edge, so toolpath_outside alone does not block.
    bool          print_blocked{false};
    std::optional<SliceSupports>   supports;
    std::optional<SliceSeams>      seams;
    std::optional<SliceFirstLayer> first_layer;
    std::optional<SliceIslands>    islands;
};

// Why a command did not run, by what the caller does next. The tools turn
// each kind into one code of Agent/ToolErrors.hpp. A command that stops after
// changing part of the project says what it changed in its message.
enum class WorkspaceError : std::uint8_t {
    None,
    InvalidId,
    // The id is not in the open project: read the ids again.
    NotFound,
    // The id is from an earlier session, or its item was removed since.
    StaleId,
    // OrcaSlicer is busy or not ready yet: try again shortly.
    Busy,
    // Another step comes first, which the message names.
    NeedsStep,
    // OrcaSlicer does not do this to this item.
    Refused,
    // OrcaSlicer tried and did not succeed.
    Failed,
    // No FFF printer or process preset is selected.
    WorkspaceUnavailable,
    InvalidArgument,
    NoChange,
    InvalidSettings,
    StaleSettings,
    // A feature handle was computed at an earlier revision.
    FeatureExpired
};

struct CommandResult
{
    WorkspaceError         error{WorkspaceError::None};
    std::string            message;
    std::optional<ObjectId> object_id;

    bool succeeded() const { return error == WorkspaceError::None; }

    static CommandResult success(std::optional<ObjectId> id = std::nullopt)
    {
        return {WorkspaceError::None, {}, id};
    }

    static CommandResult failure(WorkspaceError error, std::string message)
    {
        return {error, std::move(message), std::nullopt};
    }
};

enum class WorkspaceChangeReasons : std::uint32_t {
    None      = 0,
    Selection = 1u << 0,
    Contents  = 1u << 1,
    History   = 1u << 2,
    Transform = 1u << 3,
    Plates    = 1u << 4,
    Project   = 1u << 5,
    Settings  = 1u << 6,
    // A slice started, ended, or stopped being current. What the plates hold
    // to print changed, not the project, so it does not make a queued action stale.
    Slicing   = 1u << 7
};

constexpr WorkspaceChangeReasons operator|(WorkspaceChangeReasons lhs, WorkspaceChangeReasons rhs)
{
    return static_cast<WorkspaceChangeReasons>(static_cast<std::uint32_t>(lhs) | static_cast<std::uint32_t>(rhs));
}

constexpr WorkspaceChangeReasons operator&(WorkspaceChangeReasons lhs, WorkspaceChangeReasons rhs)
{
    return static_cast<WorkspaceChangeReasons>(static_cast<std::uint32_t>(lhs) & static_cast<std::uint32_t>(rhs));
}

inline WorkspaceChangeReasons& operator|=(WorkspaceChangeReasons& lhs, WorkspaceChangeReasons rhs)
{
    lhs = lhs | rhs;
    return lhs;
}

constexpr bool has_reason(WorkspaceChangeReasons reasons, WorkspaceChangeReasons reason)
{
    return (reasons & reason) != WorkspaceChangeReasons::None;
}

struct WorkspaceChanged
{
    ProjectSessionId       session;
    std::uint64_t          revision{0};
    WorkspaceChangeReasons reasons{WorkspaceChangeReasons::None};
};

using WorkspaceChangedCallback = std::function<void(const WorkspaceChanged&)>;

// Who made an edit: the person, unless the tool executor holds an
// IWorkspace::AgentEdit scope while its command runs. The scope says whether
// the command came from the in-app Agent or from an external tool.
enum class EditActor : std::uint8_t { Person, Agent, ExternalTool };

// What kind of edit the change log records.
//   Step     a real undo step: OrcaSlicer's snapshot_modifies_project rule;
//            label is OrcaSlicer's own step name, which may be empty
//   Undo     the undo history moved back; label is the step undone
//   Redo     the undo history moved forward; label is the step redone
//   Setting  one setting's value in force changed; label is its display name
//   Preset   a whole preset was switched; label is the new preset's name
enum class EditKind : std::uint8_t { Step, Undo, Redo, Setting, Preset };

struct WorkspaceEdit
{
    EditKind    kind{EditKind::Step};
    EditActor   actor{EditActor::Person};
    std::string label;
    // Setting only: the value before and after, written as a person reads
    // them ("Outer brim only", "8 mm"), and the preset it was edited in, in
    // English for the model.
    std::string before, after, preset;
    // Setting only. Optional so stored edits from older builds stay valid.
    std::string key;
    // Preset only: which preset was switched, "printer", "filament" or
    // "process", so the change log can draw one printer setup as one row.
    std::string location;
    // ExternalTool only: the MCP client's name for itself, when it gave one.
    std::string client;
    // Setting only: before and after in the person's language, for the change
    // log and the setup card. Empty where no shown form was made.
    std::string before_shown, after_shown;
};

using WorkspaceEditCallback = std::function<void(const WorkspaceEdit&)>;

class WorkspaceSubscription
{
public:
    WorkspaceSubscription()                                        = default;
    WorkspaceSubscription(const WorkspaceSubscription&)            = delete;
    WorkspaceSubscription& operator=(const WorkspaceSubscription&) = delete;

    WorkspaceSubscription(WorkspaceSubscription&& other) noexcept : m_unsubscribe(std::move(other.m_unsubscribe)) {}
    WorkspaceSubscription& operator=(WorkspaceSubscription&& other) noexcept
    {
        if (this != &other) {
            reset();
            m_unsubscribe = std::move(other.m_unsubscribe);
        }
        return *this;
    }

    ~WorkspaceSubscription() { reset(); }

    void reset()
    {
        if (m_unsubscribe) {
            auto unsubscribe = std::move(m_unsubscribe);
            unsubscribe();
        }
    }

    explicit operator bool() const { return static_cast<bool>(m_unsubscribe); }

private:
    explicit WorkspaceSubscription(std::function<void()> unsubscribe) : m_unsubscribe(std::move(unsubscribe)) {}
    std::function<void()> m_unsubscribe;

    friend class WorkspaceChangeHub;
    friend class WorkspaceEditHub;
    friend class Agent::ProjectPersistence;
};

// A delivery is safe to queue: it owns no workspace or observer and becomes a
// no-op when its hub is destroyed. Revision advances at commit(), before a
// consumer can observe the committed native state, rather than at delivery.
class WorkspaceChangeDelivery
{
public:
    WorkspaceChangeDelivery() = default;

    void deliver()
    {
        if (m_deliver) {
            auto deliver = std::move(m_deliver);
            deliver();
        }
    }

    explicit operator bool() const { return static_cast<bool>(m_deliver); }

private:
    explicit WorkspaceChangeDelivery(std::function<void()> deliver) : m_deliver(std::move(deliver)) {}
    std::function<void()> m_deliver;

    friend class WorkspaceChangeHub;
};

// This hub is GUI-independent. A concrete workspace mutates authoritative
// state, merges all reasons belonging to that one logical operation, calls
// commit(), and delivers before committing a later mutation. Production uses
// synchronous GUI-thread delivery so a snapshot read by the callback has the
// event's revision. A delivery may be deferred only when the owner guarantees
// that no later mutation can commit first (the teardown test exercises this).
class WorkspaceChangeHub
{
public:
    WorkspaceChangeHub() : m_state(std::make_shared<State>()) {}
    WorkspaceChangeHub(const WorkspaceChangeHub&) = delete;
    WorkspaceChangeHub& operator=(const WorkspaceChangeHub&) = delete;
    ~WorkspaceChangeHub()
    {
        m_state->alive = false;
        m_state->observers.clear();
    }

    WorkspaceSubscription subscribe(WorkspaceChangedCallback callback)
    {
        const std::uint64_t id = m_state->next_observer_id++;
        m_state->observers.emplace(id, std::move(callback));
        std::weak_ptr<State> weak_state = m_state;
        return WorkspaceSubscription([weak_state, id]() {
            if (auto state = weak_state.lock())
                state->observers.erase(id);
        });
    }

    void merge(WorkspaceChangeReasons reasons) { m_state->pending |= reasons; }
    bool has_pending() const { return m_state->pending != WorkspaceChangeReasons::None; }
    std::uint64_t revision() const { return m_state->revision; }

    WorkspaceChangeDelivery commit(ProjectSessionId session)
    {
        if (!has_pending())
            return {};

        WorkspaceChanged change{session, ++m_state->revision, m_state->pending};
        m_state->pending = WorkspaceChangeReasons::None;
        std::weak_ptr<State> weak_state = m_state;
        return WorkspaceChangeDelivery([weak_state, change]() {
            auto state = weak_state.lock();
            if (!state)
                return;

            std::vector<std::uint64_t> observer_ids;
            observer_ids.reserve(state->observers.size());
            for (const auto& observer : state->observers)
                observer_ids.emplace_back(observer.first);

            // Look up each observer immediately before invoking it. This makes
            // removing this or another subscription during dispatch safe.
            for (const std::uint64_t id : observer_ids) {
                if (!state->alive)
                    break;
                const auto observer = state->observers.find(id);
                if (observer == state->observers.end())
                    continue;
                WorkspaceChangedCallback callback = observer->second;
                callback(change);
            }
        });
    }

    std::optional<WorkspaceChanged> publish(ProjectSessionId session, WorkspaceChangeReasons reasons)
    {
        merge(reasons);
        const std::uint64_t next_revision = m_state->revision + 1;
        WorkspaceChangeDelivery delivery = commit(session);
        if (!delivery)
            return std::nullopt;
        WorkspaceChanged change{session, next_revision, reasons};
        delivery.deliver();
        return change;
    }

private:
    struct State
    {
        std::uint64_t                                  revision{0};
        std::uint64_t                                  next_observer_id{1};
        WorkspaceChangeReasons                         pending{WorkspaceChangeReasons::None};
        bool                                            alive{true};
        std::map<std::uint64_t, WorkspaceChangedCallback> observers;
    };

    std::shared_ptr<State> m_state;
};

// Delivers edits synchronously, in the order the workspace detects them. Edits
// are a feed of their own, separate from WorkspaceChanged: they do not
// advance the revision, so recording them can never make a pending Agent
// queued action stale.
class WorkspaceEditHub
{
public:
    WorkspaceEditHub() : m_state(std::make_shared<State>()) {}
    WorkspaceEditHub(const WorkspaceEditHub&) = delete;
    WorkspaceEditHub& operator=(const WorkspaceEditHub&) = delete;
    ~WorkspaceEditHub() { m_state->observers.clear(); }

    WorkspaceSubscription subscribe(WorkspaceEditCallback callback)
    {
        const std::uint64_t id = m_state->next_observer_id++;
        m_state->observers.emplace(id, std::move(callback));
        std::weak_ptr<State> weak_state = m_state;
        return WorkspaceSubscription([weak_state, id]() {
            if (auto state = weak_state.lock())
                state->observers.erase(id);
        });
    }

    void publish(const WorkspaceEdit& edit)
    {
        std::shared_ptr<State> state = m_state;
        std::vector<std::uint64_t> observer_ids;
        for (const auto& observer : state->observers)
            observer_ids.emplace_back(observer.first);
        for (const std::uint64_t id : observer_ids) {
            const auto observer = state->observers.find(id);
            if (observer == state->observers.end())
                continue;
            WorkspaceEditCallback callback = observer->second;
            callback(edit);
        }
    }

private:
    struct State
    {
        std::uint64_t                                  next_observer_id{1};
        std::map<std::uint64_t, WorkspaceEditCallback> observers;
    };

    std::shared_ptr<State> m_state;
};

struct SettingDefinition
{
    std::string key, type, label, category, description, unit;
    std::optional<double> min, max;
    std::vector<std::string> enum_values, enum_labels;
    bool writable{false};
};

struct SettingValue
{
    std::string key, value;
    bool differs_from_preset{false}, differs_from_system{false};
    SettingDefinition definition;
    // Read for an object: whether the value is the object's own override.
    std::optional<bool> overridden;
};

// Whose settings a call reads or writes: the process preset in use, one
// object's overrides on top of it (Orca's per-object settings, in its
// ModelConfig), or a filament or printer preset.
enum class SettingsScope : std::uint8_t { Process, Object, Filament, Printer };

// The caller checks that an object is in the open project. A filament or
// printer preset is named the way Orca keys it, by its name in its own
// collection; the adapter looks it up.
struct SettingsTarget
{
    SettingsScope           scope{SettingsScope::Process};
    std::optional<ObjectId> object;
    std::string             preset;
};

struct SettingIssue
{
    std::string key, code, message;
    std::vector<std::string> allowed, suggestions;
    std::optional<double> min, max;
};

struct SettingsQuery
{
    std::string    text;
    std::size_t    limit{10};
    std::string    cursor;
    bool           writable_only{false};
    bool           changed_only{false}; // only settings that differ from the saved preset
    SettingsTarget target;
};
struct SettingsSearchResult
{
    std::vector<SettingDefinition> items;
    std::string next_cursor;
    bool truncated{false};
    std::string preset; // the preset the settings belong to
    std::optional<SettingIssue> error;
};
struct SettingsReadResult
{
    std::vector<SettingValue> items;
    std::vector<std::string> unknown_keys;
    std::vector<SettingIssue> issues;
    std::string preset;
    std::optional<SettingIssue> error;
};
struct SettingsPatch
{
    std::map<std::string, std::string> changes;
    SettingsTarget                     target;
    // Save the changed preset under this name: its own name overwrites it,
    // another creates a copy, as Orca's Save does. Not for an object.
    std::optional<std::string> persist_as;
};
// Undo on the receipt of a filament preset the person saved as a copy
// (board 6): the project's filament slots that use `name` take
// `replacement`, the preset it was made from, again, and `name`, a preset of
// the person's own, is deleted as OrcaSlicer deletes one.
struct PresetRemoval
{
    std::string name, replacement;
};

struct SettingChange
{
    std::string key, before, after;
    // A preview of a process, filament or printer preset: the value saved in
    // the preset, which a change being saved reads against (before is the
    // value in force, with any unsaved edit). Absent for an object.
    std::optional<std::string> saved;
};
struct SettingsPreview
{
    bool valid{false};
    std::vector<SettingChange> changes;
    std::vector<SettingIssue> issues, warnings;
    // The preset the settings belong to: the process preset for an object.
    std::string preset;
    // Predicted secondary changes are previewed and read back alongside the
    // explicit patch. They are never accepted as extra writable input keys.
    std::vector<SettingChange> dependencies;
    // After an apply: the name the preset was saved under, empty when it
    // was not saved, and whether the preset in use still has unsaved edits.
    std::string saved_as;
    bool        preset_dirty{false};
};

// -- The All settings panel ----------------------------------------------------
// Every setting in force, read in one call for the panel that lists them all:
// the process and printer presets' settings and each filament slot's, under
// the page and group OrcaSlicer's settings tabs file them under; each plate's
// own settings; and each object's customizations. A value is OrcaSlicer's own
// serialization beside the wording people read (SettingDisplay.hpp).
struct CatalogSetting
{
    std::string key;
    std::string label;
    // The label, group, page_label and the displays are in the app's
    // language: this table is the All settings panel's alone. `page` stays
    // English for the page to compare.
    std::string page;    // the settings tab's page: Quality, Strength, ...; empty when the tab does not index it
    std::string page_label; // `page` as the person reads it
    std::string group;   // the option group within that page
    std::string value;   // raw serialized value in force
    std::string display; // the value as a person reads it
    // Set when the value differs from the saved preset: the preset's own
    // value, raw and as a person reads it.
    std::optional<std::string> preset;
    std::optional<std::string> preset_display;
    // A filament's override of a printer setting that is not set, so the
    // printer's value is in force; `inherited_display` is that value.
    bool        inherited{false};
    std::string inherited_display;
};

struct CatalogPreset
{
    std::string                 name;
    std::vector<CatalogSetting> settings;
};

struct CatalogFilament
{
    std::size_t                 slot{1}; // 1-based, as a person reads it
    std::string                 preset;
    std::string                 material;
    std::string                 colour; // "#RRGGBB", empty when the project names none
    std::vector<CatalogSetting> settings;
};

struct CatalogPlate
{
    PlateId                     id;
    std::string                 name;
    bool                        active{false};
    std::string                 bed_type;     // the plate type it prints with: its own, else the project's
    bool                        own_bed_type{false};
    // The filament keys that hold the bed temperature for that plate type,
    // for the first layer and the layers after it.
    std::string                 bed_temp_initial_key;
    std::string                 bed_temp_key;
    std::vector<CatalogSetting> own; // the settings the plate sets itself
};

struct CatalogObject
{
    ObjectId                        id;
    std::string                     name;
    std::optional<PlateId>          plate; // the plate a printable copy sits on, when one does
    std::vector<SetupLocalOverride> overrides; // `object` is unused here
};

struct SettingsCatalog
{
    bool                         available{false}; // false for a non-FFF printer
    CatalogPreset                process;
    CatalogPreset                printer;
    std::vector<CatalogFilament> filaments;
    std::vector<CatalogPlate>    plates;
    std::vector<CatalogObject>   objects;
};

// One of the All settings panel's edits on an object, naming what a row of
// its object view shows, in the catalog's words. UseProjectValue clears `key`
// wherever the object sets it to `value` as `kind` ("object", "height range",
// "part", "modifier", ...): on the object, on each height range, or on each
// volume whose catalog `target` ("object / volume") is this one. Remove
// deletes every volume of `kind` ("support blocker" or "support enforcer");
// the other fields are unused.
struct OwnSettingEdit
{
    OwnSettingAction action{OwnSettingAction::None};
    std::string      kind;
    std::string      target;
    std::string      key;
    std::string      value;
};

class IWorkspace
{
public:
    virtual ~IWorkspace() = default;

    // The production implementation must be called and observed synchronously
    // on the GUI thread. It never mutates Orca from a background thread. Each
    // successful logical change advances revision before its single callback;
    // snapshot() in that callback reports the same revision. The fake is plain
    // C++ and has no GUI-thread restriction.
    virtual WorkspaceSnapshot snapshot() const                                  = 0;
    virtual CommandResult select_object(ObjectId id)                            = 0;
    virtual CommandResult rename_object(ObjectId id, const std::string& name)   = 0;
    virtual CommandResult duplicate_object(ObjectId id)                         = 0;
    virtual CommandResult remove_object(ObjectId id)                            = 0;
    virtual CommandResult undo()                                                = 0;
    virtual CommandResult redo()                                                = 0;

    // Starts Orca's own slicing run: one plate, or every plate when no plate
    // is named. It returns once the run has started, not when it finishes --
    // the result arrives as a Plates change and is read from the snapshot, the
    // way the GUI's own Slice button behaves.
    //
    // Refuses with Busy when a slice is already running unless
    // preempt is set, because nothing in Orca records who started a run: a
    // slice in flight may be the person's, and taking it over is a decision
    // the caller must make deliberately rather than by racing.
    virtual CommandResult lay_out(const LayoutRequest& request, const std::string& job_handle, LayoutResult& result) = 0;
    virtual CommandResult place_object(ObjectId id, const PlacementRequest& request, const std::string& job_handle,
                                       PlacementResult& result) = 0;
    virtual CommandResult analyze_object(ObjectId id, const AnalysisRequest& request, ObjectAnalysis& result) const = 0;
    virtual std::vector<ObjectDetails> object_details() const = 0;

    // The Plates pane's read model and the commands that move its selection.
    // `outline` is read fresh from Orca on every call, like snapshot().
    // `select_plate` makes a plate the active one, as clicking it in Orca's own
    // plate list does; `add_plate` is the toolbar's Add plate, one undo step.
    // `select_copy` and `select_volume` select exactly that item. They fail
    // with Refused for a volume of an object with a single model part, and
    // with Failed when Orca does not select it (a copy that no plate holds).
    // A no-op selection fails with NoChange.
    virtual ProjectOutline outline() const                       = 0;
    virtual CommandResult  select_plate(PlateId id)              = 0;
    virtual CommandResult  add_plate()                           = 0;
    virtual CommandResult  select_copy(InstanceId id)            = 0;
    virtual CommandResult  select_volume(VolumeId id)            = 0;
    // A part's own commands, as Orca's object list runs them on a selected
    // part. Both select the part first, so they share select_volume's
    // refusal for a volume of a single-part object. `rename_volume` fails
    // with NoChange when the part already has that name. `set_volume_filament`
    // puts a part or a modifier on a 1-based filament slot and refuses any
    // other volume, as Orca's Change Filament does.
    virtual CommandResult  rename_volume(VolumeId id, const std::string& name) = 0;
    virtual CommandResult  set_volume_filament(VolumeId id, int slot)          = 0;
    // The plate actions that apply to this plate right now, in menu order:
    // Orca offers Delete only while another plate remains, Move to front only
    // below the first plate, and Filament grouping only on a dual-extruder
    // Bambu printer. `run_plate_action` refuses one that is not in that list
    // with Refused instead of running it anyway.
    virtual std::vector<PlateAction> plate_actions(PlateId id) const                       = 0;
    virtual CommandResult            run_plate_action(PlateId id, PlateAction action)      = 0;
    // The object actions that apply to this object now, in menu order: Filament
    // only in a multi-material job, Repair only for a mesh with problems, Split
    // only for an object that has more than one piece. `slot` is the 1-based
    // filament for Filament and ignored otherwise. A refusal by OrcaSlicer comes
    // back as Refused, and a command that changed nothing as Failed.
    virtual std::vector<ObjectAction> object_actions(ObjectId id) const                                    = 0;
    virtual CommandResult             run_object_action(ObjectId id, ObjectAction action, int slot = 0)    = 0;
    // The object list's printable switch for one copy.
    virtual CommandResult             toggle_copy_printable(InstanceId id)                                 = 0;
    // Selects the object and opens the tool on it. `Failed` when
    // OrcaSlicer won't open it (a gizmo already running, for one).
    virtual CommandResult             open_customization(ObjectId id, CustomizationTool tool)             = 0;
    virtual ConfiguredPrinter configured_printer() const = 0;
    virtual std::string current_process_preset() const = 0;
    // Read-only: evaluates compatibility without selecting, and leaves every
    // preset and the revision as they were.
    virtual PrinterSetupPreview preview_printer_setup(const PrinterSetupRequest& request) const = 0;
    // Applies in Orca's order -- printer, plate, process, filaments -- and
    // reads the result back into `applied`, substitutions included.
    virtual CommandResult apply_printer_setup(const PrinterSetupRequest& request, PrinterSetupPreview& applied) = 0;
    virtual CommandResult start_slice(std::optional<PlateId> plate, bool preempt) = 0;

    // What one plate's current slice says about itself. Returns a report whose
    // `valid` is false when the plate holds no current slice, rather than
    // failing: "not sliced yet" is an answer, not an error.
    virtual SliceReport slice_report(PlateId plate, const SliceReportRequest& request = {}) const = 0;

    // A page of presets of one kind, as Orca has them. Read-only in the strict
    // sense: it reports Orca's cached compatibility verdict and never asks for
    // a fresh one, because asking writes to preset configs and can move the
    // selection.
    virtual PresetListResult list_presets(const PresetQuery& query) const = 0;

    // Every physical printer the application knows, reachable or not. A
    // printer it has not heard from is a real answer to "what printers do I
    // have", which is not the same question setup asks.
    virtual std::vector<PrinterDevice> printers() const = 0;
    virtual SettingsSearchResult search_settings(const SettingsQuery& query) const = 0;
    virtual SettingsReadResult read_settings(const std::vector<std::string>& keys, const SettingsTarget& target = {}) const = 0;
    virtual SettingsPreview preview_settings(const SettingsPatch& patch) const = 0;
    virtual CommandResult apply_settings(const SettingsPatch& patch, const std::vector<SettingChange>& expected,
                                         SettingsPreview& applied) = 0;
    virtual CommandResult remove_filament_preset(const PresetRemoval& removal) = 0;
    // Every setting in force, for the All settings panel. Read-only, like
    // read_settings, and read fresh from Orca on every call.
    virtual SettingsCatalog settings_catalog() const = 0;
    // The panel's edit on one of the object's own settings, as one undo step
    // the person made. NoChange when nothing the object has matches any more;
    // Refused for what the panel never offers (an action of None,
    // or a customization the catalog marks with another action).
    virtual CommandResult edit_own_setting(ObjectId id, const OwnSettingEdit& edit) = 0;

    // Directory for consumer-owned files that belong to the open project and
    // travel inside its saved archive. The path changes when the
    // authoritative project is replaced, so consumers must re-resolve it
    // after every Project change rather than caching it.
    virtual std::string auxiliary_data_dir() const = 0;

    // Writes the current authoritative project (model, plates, settings) to a
    // portable project archive at file_path, excluding auxiliary data — so a
    // clean copy carries no consumer files along.
    virtual CommandResult export_project_archive(const std::string& file_path) = 0;
    virtual ProjectDetails project_details() const = 0;

    // Seeing and exporting. `render_view` draws one plate offscreen;
    // `read_attachment` reads a file the project lists as an attachment;
    // `inspect_slice` reads a current slice or a G-code file; `check_export` refuses what
    // `export_file` would refuse, without writing; the cancels stop a run
    // and say whether they stopped it.
    virtual CommandResult render_view(const RenderRequest& request, RenderedImage& image) = 0;
    virtual CommandResult read_attachment(const std::string& id, AttachmentContent& content) const = 0;
    virtual SliceInspection inspect_slice(const SliceInspectRequest& request) const = 0;
    virtual CommandResult check_export(const ExportRequest& request) const = 0;
    virtual CommandResult export_file(const ExportRequest& request, ExportResult& result) = 0;
    virtual CommandResult cancel_slice(bool& stopped) = 0;
    virtual CommandResult cancel_job(const std::string& handle, bool& stopped) = 0;
    virtual CommandResult open_project(const ProjectOpenRequest& request, LoadReport& report) = 0;
    // Replaces the open project the way open_project does (saved to its
    // version history first, unsaved preset edits then dropped) with one of
    // Orca's calibration tests. The test's edits to the presets stay
    // unsaved. A request calibration_request_problem refuses is refused
    // before anything is closed.
    virtual CommandResult generate_calibration(const CalibrationRequest& request, CalibrationResult& result) = 0;

    // Imports a model or project file's geometry into the CURRENT project,
    // adding objects rather than replacing the project. It is a single
    // undoable manufacturing change: the session is unchanged, prior IDs stay
    // valid, revision advances, and a Contents change is published. On success
    // object_id is the first added object (when one can be identified).
    virtual CommandResult import_objects(const ImportRequest& request, LoadReport& report,
                                         std::vector<ObjectId>& added) = 0;

    // Loads the person started themselves (Home, drag and drop, File menu),
    // reported once each has finished, a turn of the event loop later so the
    // project it opened is in place. Loads a tool started come back in that
    // tool's own report instead. One listener; an empty function removes it.
    virtual void set_load_report_listener(std::function<void(const LoadReport&)> listener) = 0;
    virtual CommandResult delete_items(const std::vector<DeleteItem>& items) = 0;

    // Reshaping. `preview_divide` works on a copy and changes nothing;
    // `divide_object`, `merge_objects` and `repair_object` are one undo step
    // each. A merge's result is the new object.
    virtual CommandResult preview_divide(ObjectId id, const DivideRequest& request, DivideResult& result) const = 0;
    virtual CommandResult divide_object(ObjectId id, const DivideRequest& request, DivideResult& result) = 0;
    virtual CommandResult merge_objects(const std::vector<ObjectId>& ids, ObjectId& merged) = 0;
    virtual CommandResult repair_object(ObjectId id, RepairResult& result) = 0;
    // Adds 1 to 16 shapes to one object as solid or negative parts, as one
    // undo step, and returns the new parts in the order asked. Everything is
    // checked before anything is added. A negative part that reaches none of
    // the object's solid parts would take nothing away, and is refused.
    virtual CommandResult add_shapes(ObjectId id, const std::vector<ShapeRequest>& shapes, std::vector<AddedPart>& added) = 0;

    // Regions. `plan_regions` resolves requests against the open project and
    // the stored records without changing anything: each planned record says
    // what its artifacts will be. `apply_regions` removes the artifacts of the
    // records being replaced and generates the planned ones, as one undo step,
    // and returns the records as generated. `remove_regions` removes records'
    // artifacts as one undo step. `region_status` finds each record's object
    // and says whether its geometry and artifacts are still there.
    virtual CommandResult plan_regions(const std::vector<RegionRequest>& requests, const std::vector<RegionRecord>& stored,
                                       std::vector<RegionRecord>& planned) const = 0;
    virtual CommandResult apply_regions(const std::vector<RegionRecord>& planned, const std::vector<RegionRecord>& replaced,
                                        std::vector<RegionRecord>& applied) = 0;
    virtual CommandResult remove_regions(const std::vector<RegionRecord>& records) = 0;
    virtual std::vector<RegionStatus> region_status(const std::vector<RegionRecord>& records) const = 0;

    virtual WorkspaceSubscription subscribe(WorkspaceChangedCallback callback) = 0;
    // The change log's feed: every edit, delivered synchronously as the
    // workspace detects it and stamped with the actor in force.
    WorkspaceSubscription subscribe_edits(WorkspaceEditCallback callback) { return m_edits.subscribe(std::move(callback)); }

    // Held by the tool executor around a command, so the edits the command
    // causes are attributed to its caller. Everything else is the person's.
    class AgentEdit
    {
    public:
        explicit AgentEdit(IWorkspace& workspace, EditActor actor = EditActor::Agent, std::string client = {})
            : m_workspace(workspace), m_outer(workspace.m_edit_actor), m_outer_client(std::move(workspace.m_edit_client))
        {
            m_workspace.m_edit_actor  = actor;
            m_workspace.m_edit_client = std::move(client);
        }
        ~AgentEdit()
        {
            m_workspace.m_edit_actor  = m_outer;
            m_workspace.m_edit_client = std::move(m_outer_client);
        }
        AgentEdit(const AgentEdit&) = delete;
        AgentEdit& operator=(const AgentEdit&) = delete;

    private:
        IWorkspace& m_workspace;
        EditActor   m_outer;
        std::string m_outer_client;
    };

    // Held by the tool executor around a call's run: a dialog of the app's
    // that opens meanwhile and that no listener nearer to it answers is
    // answered with the least change instead of shown. finish() lists them.
    class ToolCallDialogs
    {
    public:
        explicit ToolCallDialogs(IWorkspace& workspace) : m_workspace(workspace), m_token(workspace.open_tool_call_dialogs()) {}
        ~ToolCallDialogs()
        {
            if (!m_finished)
                m_workspace.close_tool_call_dialogs(m_token);
        }
        std::vector<OrcaMessage> finish()
        {
            m_finished = true;
            return m_workspace.close_tool_call_dialogs(m_token);
        }
        ToolCallDialogs(const ToolCallDialogs&)            = delete;
        ToolCallDialogs& operator=(const ToolCallDialogs&) = delete;

    private:
        IWorkspace&   m_workspace;
        std::uint64_t m_token;
        bool          m_finished{false};
    };

protected:
    // A workspace with no dialogs of its own answers none.
    virtual std::uint64_t            open_tool_call_dialogs() { return 0; }
    virtual std::vector<OrcaMessage> close_tool_call_dialogs(std::uint64_t) { return {}; }

    void publish_edit(WorkspaceEdit edit)
    {
        edit.actor  = m_edit_actor;
        edit.client = m_edit_client;
        m_edits.publish(edit);
    }

private:
    WorkspaceEditHub              m_edits;
    EditActor                     m_edit_actor{EditActor::Person};
    std::string                   m_edit_client;
};

} // namespace Slic3r::GUI::JusPrin::Workspace
