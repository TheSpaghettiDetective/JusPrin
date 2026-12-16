#include "SliceCheckProblems.hpp"

#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/format.hpp"

#include <boost/format.hpp>

#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r::GUI::JusPrin::Workspace {

namespace {

// "1, 3" for filaments 0 and 2: OrcaSlicer counts them from one for people.
std::string filament_numbers(const std::set<int>& filaments)
{
    std::string text;
    for (const int filament : filaments)
        text += (text.empty() ? "" : ", ") + std::to_string(filament + 1);
    return text;
}

} // namespace

std::vector<SliceCheckProblem> slice_check_problems(const GCodeProcessorResult& result)
{
    std::vector<SliceCheckProblem> problems;

    // Which nozzle each filament was given and could not reach with, in
    // the sentences OrcaSlicer uses for it.
    const bool bbl = wxGetApp().preset_bundle->is_bbl_vendor();
    const auto nozzle = [bbl](int index, bool always_named) {
        if (bbl || always_named)
            return index == 0 ? _u8L("left nozzle") : _u8L("right nozzle");
        return (boost::format(_u8L("Tool %d")) % (index + 1)).str();
    };
    // `sentence` words one nozzle's line: OrcaSlicer's plural message for
    // that many filaments, their numbers and the nozzle's name.
    using Sentence = std::string (*)(std::size_t count, const std::string& filaments, const std::string& nozzle);
    const auto per_nozzle = [&](const std::map<int, std::vector<std::pair<int, int>>>& errors, const char* code, Sentence sentence,
                                bool always_named, NotificationType kind) {
        std::string text;
        for (const auto& [index, filaments_and_objects] : errors) {
            std::set<int> filaments;
            for (const auto& [filament, object] : filaments_and_objects)
                filaments.insert(filament);
            text += (text.empty() ? "" : "\n") + sentence(filaments_and_objects.size(), filament_numbers(filaments), nozzle(index, always_named));
        }
        if (!text.empty())
            problems.push_back({code, text, kind});
    };
    if (result.gcode_check_result.error_code & 1)
        per_nozzle(
            result.gcode_check_result.print_area_error_infos, "nozzle_printable_area",
            [](std::size_t count, const std::string& filaments, const std::string& nozzle) {
                return format(_L_PLURAL("Filament %1% is placed in the %2%, but the generated G-code path exceeds the printable range of the %2%.",
                                        "Filaments %1% are placed in the %2%, but the generated G-code path exceeds the printable range of the %2%.",
                                        count),
                              filaments, nozzle);
            },
            false, NotificationType::BBLSliceLimitError);
    if (result.gcode_check_result.error_code & (1 << 1))
        per_nozzle(
            result.gcode_check_result.print_height_error_infos, "nozzle_printable_height",
            [](std::size_t count, const std::string& filaments, const std::string& nozzle) {
                return format(_L_PLURAL("Filament %1% is placed in the %2%, but the generated G-code path exceeds the printable height of the %2%.",
                                        "Filaments %1% are placed in the %2%, but the generated G-code path exceeds the printable height of the %2%.",
                                        count),
                              filaments, nozzle);
            },
            true, NotificationType::BBLSliceMultiExtruderHeightOutside);

    if (const std::vector<int>& unprintable = result.filament_printable_reuslt.conflict_filament; !unprintable.empty()) {
        std::string numbers;
        for (const int filament : unprintable)
            numbers += std::to_string(filament + 1) + " ";
        problems.push_back({"filament_unprintable_on_plate",
                            (boost::format(_u8L("Filaments %s cannot be printed directly on the surface of this plate.")) % numbers).str(),
                            NotificationType::BBLBedFilamentIncompatible});
    }
    return problems;
}

} // namespace Slic3r::GUI::JusPrin::Workspace
