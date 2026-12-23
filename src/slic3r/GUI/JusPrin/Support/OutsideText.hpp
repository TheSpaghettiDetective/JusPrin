#pragma once

// Text that comes from outside JusPrin's code. JusPrin's strings are UTF-8;
// on Windows OrcaSlicer's undo step names and the C++ library's errors can be
// in the system's code page instead. Decode such text where it comes in.
// JsonText.hpp catches what is missed, but can only drop the letters.

#include <string>

#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/JusPrin/Support/Utf8.hpp"

namespace Slic3r::GUI::JusPrin {

// `text` as UTF-8. OrcaSlicer names some undo steps in the code page and some
// in UTF-8, so what already is UTF-8 stays as it is.
inline std::string outside_text(const std::string& text) { return is_valid_utf8(text) ? text : decode_path(text.c_str()); }

} // namespace Slic3r::GUI::JusPrin
