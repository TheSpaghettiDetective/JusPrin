#include "AppFolders.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Slic3r::GUI::JusPrin {
namespace fs = std::filesystem;

fs::path environment_path(const char* name)
{
#ifdef _WIN32
    const std::wstring key(name, name + std::strlen(name));
    std::wstring value(MAX_PATH, L'\0');
    DWORD size = GetEnvironmentVariableW(key.c_str(), value.data(), DWORD(value.size()));
    if (size > value.size()) {
        value.resize(size);
        size = GetEnvironmentVariableW(key.c_str(), value.data(), DWORD(value.size()));
    }
    value.resize(size <= value.size() ? size : 0);
    return fs::path(value);
#else
    const char* value = std::getenv(name);
    return value ? fs::u8path(value) : fs::path();
#endif
}

UserFolders user_folders()
{
    UserFolders folders;
#ifdef _WIN32
    const fs::path profile = environment_path("USERPROFILE");
    folders.home = profile.empty() ? fs::current_path() : profile;
    const fs::path appdata = environment_path("APPDATA");
    folders.app_data = appdata.empty() ? folders.home : appdata;
    folders.programs = environment_path("ProgramFiles");
#elif defined(__APPLE__)
    const fs::path home = environment_path("HOME");
    folders.home = home.empty() ? fs::current_path() : home;
    folders.app_data = folders.home / "Library" / "Application Support";
#else
    const fs::path home = environment_path("HOME");
    folders.home = home.empty() ? fs::current_path() : home;
    const fs::path xdg = environment_path("XDG_CONFIG_HOME");
    folders.app_data = xdg.empty() ? folders.home / ".config" : xdg;
#endif
    return folders;
}

std::string without_home_folder(std::string text, const fs::path& home)
{
    const std::string named = home.u8string();
    // Not a folder of the person's own, as a service's home can be.
    if (home == home.root_path())
        return text;
    // As the system writes it, with "/" on Windows, and inside JSON.
    std::string slashes = named, escaped;
    std::replace(slashes.begin(), slashes.end(), '\\', '/');
    for (const char c : named)
        escaped.append(c == '\\' ? 2 : 1, c);
    const auto in_a_name = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_' ||
               static_cast<unsigned char>(c) >= 0x80;
    };
    for (const std::string& folder : {escaped, named, slashes})
        for (std::size_t at = text.find(folder); at != std::string::npos; at = text.find(folder, at + 1)) {
            const std::size_t after = at + folder.size();
            if (after == text.size() || !in_a_name(text[after]))
                text.replace(at, folder.size(), "~");
        }
    return text;
}

fs::path default_app_folder(const std::string& name) { return user_folders().app_data / fs::u8path(name); }

std::vector<fs::path> orca_data_folders(const UserFolders& folders)
{
    std::vector<fs::path> candidates;
#ifdef _WIN32
    if (!folders.programs.empty())
        candidates.push_back(folders.programs / "OrcaSlicer" / "data_dir");
#endif
    candidates.push_back(folders.app_data / "OrcaSlicer");
#if !defined(_WIN32) && !defined(__APPLE__)
    for (const char* id : {"com.orcaslicer.OrcaSlicer", "io.github.orcaslicer.OrcaSlicer", "io.github.softfever.OrcaSlicer"})
        candidates.push_back(folders.home / ".var" / "app" / id / "config" / "OrcaSlicer");
#endif
    return candidates;
}

fs::path installed_app_folder(const std::vector<fs::path>& candidates, const fs::path& fallback, const char* override_variable)
{
    if (std::getenv(override_variable) != nullptr)
        return environment_path(override_variable);
    std::error_code error;
    for (const fs::path& candidate : candidates)
        if (fs::is_directory(candidate, error))
            return candidate;
    return fallback;
}

} // namespace Slic3r::GUI::JusPrin
