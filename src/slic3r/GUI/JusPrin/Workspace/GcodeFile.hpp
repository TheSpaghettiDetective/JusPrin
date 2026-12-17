#pragma once

// Reading a G-code file from disk for slice_inspect: a file the person
// attached, or the copy a project kept of a print. OrcaSlicer's own readers do
// the work, the ones its G-code preview uses. GUI-free, so it is testable on
// its own.

#include "Workspace.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace Slic3r {
class DynamicPrintConfig;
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

// The settings in the file's own settings block whose value is not the
// project's. `project` is as OrcaSlicer would slice it now: the file holds the
// values chosen for the printer's nozzles, not the presets' own lists. The
// main settings are given whether or not they differ: asked what a file was
// printed with, the model otherwise took a listed setting with a similar name
// for one that was not listed because it was the same. With no settings to read, `reason` says why.
void compare_gcode_settings(const std::string& path, const DynamicPrintConfig& project, SliceInspection& inspection);

} // namespace Slic3r::GUI::JusPrin::Workspace
