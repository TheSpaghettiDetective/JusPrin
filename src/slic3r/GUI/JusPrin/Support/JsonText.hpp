#pragma once

// JSON as text, for everything JusPrin saves or sends that can hold text it
// did not write itself: OrcaSlicer's undo step names, the system's error
// messages, file names.

#include <string>

#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

namespace Slic3r::GUI::JusPrin {

// `value.dump(...)`, except that text that is not UTF-8 does not stop it.
// nlohmann throws on such text, so one unreadable letter in a name would stop
// every save of the project. As OrcaSlicer does in its own JSON, U+FFFD is
// written in its place; the log says so, because the text should have been
// decoded where it came in (OutsideText.hpp).
template<class Json> std::string json_text(const Json& value, int indent = -1, bool ensure_ascii = false)
{
    try {
        return value.dump(indent, ' ', ensure_ascii);
    } catch (const typename Json::type_error& error) {
        if (error.id != 316) // the one for text that is not UTF-8
            throw;
        BOOST_LOG_TRIVIAL(error) << "Text that is not UTF-8 reached JSON; its unreadable bytes were replaced: " << error.what();
        return value.dump(indent, ' ', ensure_ascii, Json::error_handler_t::replace);
    }
}

} // namespace Slic3r::GUI::JusPrin
