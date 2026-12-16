#pragma once

#include <string>
#include <vector>

namespace Slic3r {
struct GCodeProcessorResult;
}
namespace Slic3r::GUI {
enum class NotificationType;
}

namespace Slic3r::GUI::JusPrin::Workspace {

struct SliceCheckProblem
{
    std::string      code;
    std::string      message; // OrcaSlicer's own sentence
    NotificationType notice;  // the notification OrcaSlicer gives it when its preview loads the slice
};

// What OrcaSlicer's check at the end of a slice stored on the result and
// refuses to print for: a filament's nozzle that cannot reach part of its
// path, and a filament this plate's surface cannot take. The print-issue chip
// and slice_report both read it, so the person and the agent are told the
// same. A path off the bed is stored there too; each caller words that one
// with the preview's check, which is stricter.
std::vector<SliceCheckProblem> slice_check_problems(const GCodeProcessorResult& result);

} // namespace Slic3r::GUI::JusPrin::Workspace
