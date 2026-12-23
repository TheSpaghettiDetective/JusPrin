#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

namespace Slic3r::GUI::JusPrin {

// Writes `content` to `path`, creating its folder, through a temporary file
// renamed into place, so a crash never leaves a cut-short file. Throws with
// the file system's reason when any part of it fails.
void write_file(const std::filesystem::path& path, const std::string& content);

// The system will not let a read of a path inside `folder`, or a write into
// it, happen: no permission, a read-only volume or a full disk. The person
// can change that. Any other file system error is ours.
bool system_refused(const std::filesystem::filesystem_error& error, const std::filesystem::path& folder);

// The system's own words for `error`, in UTF-8. std::error_code::message()
// gives them in the system's code page on Windows.
std::string system_message(const std::error_code& error);

// Why `path` is not a file that can be read, as a sentence that calls it
// `name`: nothing is there, it is a folder, or the system's own words. Nothing
// when it is a file.
std::optional<std::string> why_not_a_file(const std::filesystem::path& path, const std::string& name);
// The same for a path a caller gave, which must also be a full one.
std::optional<std::string> why_not_a_full_file_path(const std::string& path);

} // namespace Slic3r::GUI::JusPrin
