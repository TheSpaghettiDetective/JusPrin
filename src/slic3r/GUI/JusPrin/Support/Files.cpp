#include "Files.hpp"

#include <boost/system/error_code.hpp>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

namespace Slic3r::GUI::JusPrin {

void write_file(const std::filesystem::path& path, const std::string& content)
{
    std::filesystem::create_directories(path.parent_path());
    // Appended to the path itself: path.string() on Windows converts to the
    // system's code page, and throws for a name with characters outside it.
    std::filesystem::path temp = path;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out.is_open())
            throw std::runtime_error("could not create " + temp.u8string() + ": " + std::strerror(errno));
        out << content;
        out.close();
        if (!out)
            throw std::runtime_error("could not write " + temp.u8string() + ": " + std::strerror(errno));
    }
    std::filesystem::rename(temp, path);
}

bool system_refused(const std::filesystem::filesystem_error& error, const std::filesystem::path& folder)
{
    const std::error_code code = error.code();
    if (code != std::errc::permission_denied && code != std::errc::operation_not_permitted &&
        code != std::errc::read_only_file_system && code != std::errc::no_space_on_device)
        return false;
    const std::filesystem::path& path = error.path1().empty() ? error.path2() : error.path1();
    const std::filesystem::path  inside = path.lexically_normal().lexically_relative(folder.lexically_normal());
    return !path.empty() && !inside.empty() && *inside.begin() != "..";
}

std::string system_message(const std::error_code& error)
{
    // Boost's text for the same code is UTF-8 on Windows too, where the build
    // sets BOOST_SYSTEM_USE_UTF8, and has no full stop at its end.
    if (error.category() == std::system_category())
        return boost::system::error_code(error.value(), boost::system::system_category()).message();
    return error.message();
}

std::optional<std::string> why_not_a_file(const std::filesystem::path& path, const std::string& name)
{
    std::error_code error;
    switch (std::filesystem::status(path, error).type()) {
    case std::filesystem::file_type::regular: return std::nullopt;
    case std::filesystem::file_type::not_found: return "There is no file " + name + ".";
    case std::filesystem::file_type::directory: return name + " is a folder, not a file.";
    default:
        if (!error)
            return name + " is not a regular file.";
        return "The system did not let the app look at " + name + ": " + system_message(error) + ".";
    }
}

std::optional<std::string> why_not_a_full_file_path(const std::string& path)
{
    const std::filesystem::path file = std::filesystem::u8path(path);
    if (!file.is_absolute())
        return path + " is not a full path. Give the absolute path of the file.";
    return why_not_a_file(file, path);
}

} // namespace Slic3r::GUI::JusPrin
