#pragma once

// Reading a G-code file from disk for slice_inspect: a file the person
// attached, or the copy a project kept of a print. OrcaSlicer's own readers do
// the work, the ones its G-code preview uses. GUI-free, so it is testable on
// its own.

#include "Workspace.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {
class DynamicPrintConfig;
class PresetBundle;
struct GCodeProcessorResult;
}

namespace Slic3r::GUI::JusPrin::Workspace {

// The preview's own layer split: a new layer at each new layer id, its height
// the last extrusion's, its time the moves' times summed.
std::vector<SliceLayer> slice_layers(const GCodeProcessorResult& result);

// The same for a file from disk. With no layers, `reason` says why.
//
// Not while the app slices: OrcaSlicer's reader picks the layer markers by a
// flag the slicing thread reads too. Throws std::logic_error when the file
// cannot be opened: the callers name files the app itself stored.
struct GcodeFileLayers
{
    std::vector<SliceLayer> layers;
    std::string             reason;
};
GcodeFileLayers gcode_file_layers(const std::string& path);

// The text from line `first` (0-based), up to 64 KB of whole lines.
void read_gcode_lines(const std::string& path, std::size_t first, SliceInspection& inspection);

// The project's settings as OrcaSlicer would slice a plate with them now, and
// so as it would write them in the G-code: the presets' whole lists, one after
// the other for each filament slot, which Print::apply then fits to the
// printer's nozzles. `plate` holds the settings the plate has of its own, such
// as its plate type. The maps are the plate's, for a printer with several
// nozzles. The counts, of the plate's objects and of the filaments they use,
// decide what OrcaSlicer switches off, such as the prime tower of a single
// filament. The print host's address and key are left out.
DynamicPrintConfig settings_as_sliced(const PresetBundle&                    bundle,
                                      const DynamicPrintConfig&              plate,
                                      const std::optional<std::vector<int>>& filament_maps,
                                      const std::optional<std::vector<int>>& filament_volume_maps,
                                      int                                    objects,
                                      int                                    filaments);

// The settings in the file's own settings block whose value is not the
// project's. `project` comes from settings_as_sliced: the file holds the
// values chosen for the printer's nozzles, not the presets' own lists. The
// main settings are given whether or not they differ: asked what a file was
// printed with, the model otherwise took a listed setting with a similar name
// for one that was not listed because it was the same. With no settings to read, `reason` says why.
void compare_gcode_settings(const std::string& path, const DynamicPrintConfig& project, SliceInspection& inspection);

} // namespace Slic3r::GUI::JusPrin::Workspace
