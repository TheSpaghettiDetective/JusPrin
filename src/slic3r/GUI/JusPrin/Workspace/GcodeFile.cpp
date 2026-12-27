#include "GcodeFile.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/JusPrin/Workspace/Workspace.hpp"

#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <cstddef>
#include <ios>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r::GUI::JusPrin::Workspace {
namespace {

constexpr std::size_t kGcodeBytes   = 64 * 1024;
constexpr std::size_t kSettingBytes = 300;

boost::nowide::ifstream open_gcode(const std::string& path)
{
    boost::nowide::ifstream file(path, std::ios::binary);
    if (!file) {
        BOOST_LOG_TRIVIAL(error) << "Could not open the G-code file " << path;
        throw std::logic_error("The G-code file could not be opened");
    }
    return file;
}

// What OrcaSlicer's reader said about the file, for the AI, which knows the
// file by its id: some of its errors name the file by its whole path, which
// holds the person's own folder names.
std::string reader_said(const RuntimeError& error, const std::string& path)
{
    BOOST_LOG_TRIVIAL(warning) << "OrcaSlicer's reader refused the G-code file " << path << ": " << error.what();
    std::string said = error.what();
    for (std::size_t at = said.find(path); at != std::string::npos; at = said.find(path, at))
        said.replace(at, path.size(), "the file");
    return said;
}

// How the file marks its layers: the way Bambu Lab printers' G-code does, the
// way every other printer's does, or not at all, as Cura's files are.
enum class Markers { None, BambuLab, Other };
Markers layer_markers(const std::string& path)
{
    boost::nowide::ifstream file = open_gcode(path);
    for (std::string line; std::getline(file, line);) {
        if (line.rfind("; CHANGE_LAYER", 0) == 0)
            return Markers::BambuLab;
        if (line.rfind(";LAYER_CHANGE", 0) == 0)
            return Markers::Other;
    }
    return Markers::None;
}

// OrcaSlicer's reader chooses the markers by this flag, which belongs to the
// selected printer and is put back.
class ReadAsBambuLab
{
public:
    explicit ReadAsBambuLab(bool bambu) : m_before(GCodeProcessor::s_IsBBLPrinter) { GCodeProcessor::s_IsBBLPrinter = bambu; }
    ~ReadAsBambuLab() { GCodeProcessor::s_IsBBLPrinter = m_before; }
    ReadAsBambuLab(const ReadAsBambuLab&)            = delete;
    ReadAsBambuLab& operator=(const ReadAsBambuLab&) = delete;

private:
    bool m_before;
};

} // namespace

std::vector<SliceLayer> slice_layers(const GCodeProcessorResult& result)
{
    std::vector<SliceLayer>            layers;
    std::vector<std::set<std::string>> roles;
    const auto normal = std::size_t(PrintEstimatedStatistics::ETimeMode::Normal);
    for (const GCodeProcessorResult::MoveVertex& move : result.moves) {
        if (move.layer_id >= layers.size()) {
            layers.resize(move.layer_id + 1);
            roles.resize(move.layer_id + 1);
        }
        SliceLayer& layer = layers[move.layer_id];
        layer.index       = move.layer_id;
        layer.seconds += move.time[normal];
        // What the G-code does here besides printing: a pause or a filament
        // change is often where a print went wrong.
        const char* event = move.type == EMoveType::Pause_Print  ? "pause" :
                            move.type == EMoveType::Color_change ? "color_change" :
                            move.type == EMoveType::Tool_change  ? "filament_change" :
                            move.type == EMoveType::Custom_GCode ? "custom_gcode" : nullptr;
        if (event != nullptr && std::find(layer.events.begin(), layer.events.end(), event) == layer.events.end())
            layer.events.push_back(event);
        if (move.type != EMoveType::Extrude || move.extrusion_role == erCustom)
            continue;
        const bool first = roles[move.layer_id].empty();
        roles[move.layer_id].insert(ExtrusionEntity::role_to_string(move.extrusion_role));
        const auto widen = [first](double& low, double& high, double value) {
            low  = first ? value : std::min(low, value);
            high = first ? value : std::max(high, value);
        };
        layer.z      = move.position.z();
        layer.height = move.height;
        widen(layer.speed_min, layer.speed_max, move.feedrate);
        widen(layer.fan_min, layer.fan_max, move.fan_speed);
        widen(layer.temperature_min, layer.temperature_max, move.temperature);
        widen(layer.flow_min, layer.flow_max, move.volumetric_rate());
    }
    for (std::size_t index = 0; index < layers.size(); ++index)
        layers[index].roles.assign(roles[index].begin(), roles[index].end());
    return layers;
}

GcodeFileLayers gcode_file_layers(const std::string& path)
{
    GcodeFileLayers read;
    const Markers   markers = layer_markers(path);
    if (markers == Markers::None) {
        read.reason = "This file does not mark its layers in a way the app knows. View gcode still reads its lines.";
        return read;
    }
    const ReadAsBambuLab flag(markers == Markers::BambuLab);
    GCodeProcessor       processor;
    processor.init_filament_maps_and_nozzle_type_when_import_only_gcode();
    try {
        processor.process_file(path);
    } catch (const RuntimeError& error) {
        // The file opened, so what the reader refuses is in its contents, such
        // as a file cut off before its settings.
        read.reason = std::string("The app could not read this file's layers (") + reader_said(error, path) + "). View gcode still reads its lines.";
        return read;
    }
    read.layers = slice_layers(processor.extract_result());
    return read;
}

void read_gcode_lines(const std::string& path, std::size_t first, SliceInspection& inspection)
{
    boost::nowide::ifstream file = open_gcode(path);
    std::string             line;
    std::size_t             number = 0;
    while (number < first && std::getline(file, line))
        ++number;
    inspection.first_line = number;
    while (std::getline(file, line)) {
        if (inspection.gcode.size() + line.size() + 1 > kGcodeBytes) {
            inspection.next = number;
            break;
        }
        inspection.gcode += line;
        inspection.gcode += '\n';
        ++number;
    }
}

DynamicPrintConfig settings_as_sliced(const PresetBundle&                    bundle,
                                      const DynamicPrintConfig&              plate,
                                      const std::optional<std::vector<int>>& filament_maps,
                                      const std::optional<std::vector<int>>& filament_volume_maps,
                                      int                                    objects,
                                      int                                    filaments)
{
    // false, as Plater::priv::update_background_process asks for them: with
    // true, full_config keeps one value per filament of settings that have
    // more, and does not number the filament slots.
    DynamicPrintConfig       settings = bundle.full_config(false, filament_maps, filament_volume_maps);
    const DynamicPrintConfig secure   = bundle.full_config_secure();
    for (const std::string& key : settings.keys())
        if (!secure.has(key))
            settings.erase(key);
    // As BackgroundSlicingProcess::apply does.
    settings.apply(plate);
    // Print::apply counts these in the model, which the settings do not need
    // otherwise, so the print below has none.
    settings.normalize_fdm_1();
    settings.normalize_fdm_2(objects, filaments);
    Print print;
    print.apply(Model(), std::move(settings));
    return print.full_print_config();
}

void compare_gcode_settings(const std::string& path, const DynamicPrintConfig& project, SliceInspection& inspection)
{
    boost::nowide::ifstream text = open_gcode(path);
    DynamicPrintConfig      file;
    try {
        file.load_from_gcode_file(path, ForwardCompatibilitySubstitutionRule::EnableSilent);
    } catch (const RuntimeError& error) {
        // Another slicer's file, or one cut off before its settings. Where the
        // settings usually are keeps the model from reading the file from its
        // start, 64 KB at a time.
        std::size_t lines = 0;
        for (std::string line; std::getline(text, line);)
            ++lines;
        inspection.reason = std::string("The app could not read this file's settings (") + reader_said(error, path) +
                            "). View gcode still reads its lines: it has " + std::to_string(lines) +
                            ", and slicers usually write their settings in the last few hundred, as comments.";
        return;
    }
    // What OrcaSlicer works out or rewrites itself, so the file's value is not
    // one anybody set: the names of the settings that differ from the stock
    // profiles, the colours its preview shows, the filament slots and the scarf
    // seam flag it derives, the flush volumes it writes already multiplied, and
    // the thumbnail list it respaces.
    static const std::set<std::string> written_by_the_slice{"different_settings_to_system", "extruder_colour",      "filament_map_2",
                                                            "has_scarf_joint_seam",         "flush_volumes_matrix", "thumbnails"};
    // What people ask of a print: its machine and material, and what decides
    // its strength, finish and adhesion.
    for (const char* key : {"printer_settings_id", "nozzle_diameter", "filament_type", "layer_height", "initial_layer_print_height",
                            "wall_loops", "top_shell_layers", "bottom_shell_layers", "sparse_infill_density", "sparse_infill_pattern",
                            "nozzle_temperature", "nozzle_temperature_initial_layer", "fan_min_speed", "fan_max_speed",
                            "filament_flow_ratio", "outer_wall_speed", "enable_support", "brim_type"})
        if (file.has(key))
            inspection.main_settings.emplace_back(key, file.opt_serialize(key));
    for (const std::string& key : file.keys()) {
        if (!project.has(key) || written_by_the_slice.count(key) != 0)
            continue;
        std::string then = file.opt_serialize(key), now = project.opt_serialize(key);
        if (then == now)
            continue;
        if (then.size() > kSettingBytes || now.size() > kSettingBytes)
            inspection.long_settings.push_back(key);
        else
            inspection.settings.push_back({key, std::move(then), std::move(now)});
    }
}

} // namespace Slic3r::GUI::JusPrin::Workspace
