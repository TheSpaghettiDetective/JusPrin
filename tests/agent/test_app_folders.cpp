// Unit tests for where apps keep their per-user data, and how first launch
// finds another app's folder: the first of its folders that is there, the
// platform's default, or a variable's.

#include <catch2/catch_all.hpp>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/JusPrin/Support/AppFolders.hpp"
#include "slic3r/GUI/JusPrin/V1Import/V1Import.hpp"

#ifdef _WIN32
#include "slic3r/GUI/JusPrin/Mcp/McpCatalog.hpp"
#include <fstream>
#endif

#include <cstdlib>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r::GUI::JusPrin;
namespace fs = std::filesystem;

namespace {

void set_env(const char* name, const std::optional<std::string>& value)
{
#ifdef _WIN32
    // Windows has no empty variable: "" removes it.
    _putenv_s(name, value ? value->c_str() : "");
#else
    if (value)
        setenv(name, value->c_str(), 1);
    else
        unsetenv(name);
#endif
}

// Sets a variable for one test and puts back what was there.
class ScopedEnv
{
public:
    ScopedEnv(const char* name, std::optional<std::string> value) : m_name(name)
    {
        if (const char* before = std::getenv(name))
            m_before = before;
        set_env(name, value);
    }
    ~ScopedEnv() { set_env(m_name, m_before); }

private:
    const char*                m_name;
    std::optional<std::string> m_before;
};

} // namespace

TEST_CASE("a report's text does not name the person's home folder", "[app_folders]")
{
    const fs::path home = fs::u8path("/Users/Jos\xC3\xA9");
    CHECK(without_home_folder("The file /Users/Jos\xC3\xA9/a b/c.stl could not be read: /Users/Jos\xC3\xA9 is locked", home) ==
          "The file ~/a b/c.stl could not be read: ~ is locked");
    CHECK(without_home_folder("nothing to hide", home) == "nothing to hide");
    // Another folder whose name only starts the same.
    CHECK(without_home_folder("/Users/Jos\xC3\xA9-old/c.stl", home) == "/Users/Jos\xC3\xA9-old/c.stl");
    // No home folder, or the root of the disk, as a service's can be.
    CHECK(without_home_folder("/etc/hosts", fs::path()) == "/etc/hosts");
    CHECK(without_home_folder("/etc/hosts", fs::path("/")) == "/etc/hosts");
    // Both ways a path is written on Windows, and as JSON writes one.
    const fs::path profile = fs::u8path("C:\\Users\\Jos\xC3\xA9");
    CHECK(without_home_folder("C:\\Users\\Jos\xC3\xA9\\c.stl and C:/Users/Jos\xC3\xA9/c.stl", profile) == "~\\c.stl and ~/c.stl");
    CHECK(without_home_folder(R"({"path":"C:\\Users\\Ann\\c.stl"})", fs::u8path("C:\\Users\\Ann")) == R"({"path":"~\\c.stl"})");
}

TEST_CASE("apps keep their data where the platform puts per-user app data", "[app_folders]")
{
#ifdef _WIN32
    ScopedEnv profile("USERPROFILE", "C:\\Users\\alex");
    ScopedEnv appdata("APPDATA", "C:\\Users\\alex\\AppData\\Roaming");
    CHECK(user_folders().app_data == fs::u8path("C:\\Users\\alex\\AppData\\Roaming"));
    CHECK(default_app_folder("OrcaSlicer") == fs::u8path("C:\\Users\\alex\\AppData\\Roaming") / "OrcaSlicer");
#elif defined(__APPLE__)
    ScopedEnv home("HOME", "/Users/alex");
    CHECK(user_folders().app_data == fs::path("/Users/alex/Library/Application Support"));
    CHECK(default_app_folder("OrcaSlicer") == fs::path("/Users/alex/Library/Application Support/OrcaSlicer"));
#else
    ScopedEnv home("HOME", "/home/alex");
    {
        ScopedEnv xdg("XDG_CONFIG_HOME", std::nullopt);
        CHECK(default_app_folder("OrcaSlicer") == fs::path("/home/alex/.config/OrcaSlicer"));
    }
    ScopedEnv xdg("XDG_CONFIG_HOME", "/home/alex/settings");
    CHECK(default_app_folder("OrcaSlicer") == fs::path("/home/alex/settings/OrcaSlicer"));
#endif
}

#ifdef _WIN32
namespace {
// Sets a variable through the wide API for one test, as Windows itself does
// for a user folder whose name is not plain ASCII.
class ScopedWideEnv
{
public:
    ScopedWideEnv(const wchar_t* name, const wchar_t* value) : m_name(name)
    {
        if (const wchar_t* before = _wgetenv(name))
            m_before = before;
        _wputenv_s(name, value);
    }
    ~ScopedWideEnv() { _wputenv_s(m_name, m_before ? m_before->c_str() : L""); }

private:
    const wchar_t*              m_name;
    std::optional<std::wstring> m_before;
};
} // namespace

// The narrow environment holds these in the active code page, not UTF-8, so
// they have to be read as UTF-16 (JUSPRIN-APP-M: a user folder with an
// accented letter lost JusPrin's view at every launch).
TEST_CASE("user folders whose names are not ASCII are read as they are", "[app_folders]")
{
    ScopedWideEnv profile(L"USERPROFILE", L"C:\\Users\\Jos\u00e9");
    ScopedWideEnv appdata(L"APPDATA", L"C:\\Users\\Jos\u00e9\\AppData\\Roaming");
    ScopedWideEnv programs(L"ProgramFiles", L"C:\\Programme \u5c0f");
    const UserFolders folders = user_folders();
    CHECK(folders.home == fs::path(L"C:\\Users\\Jos\u00e9"));
    CHECK(folders.app_data == fs::path(L"C:\\Users\\Jos\u00e9\\AppData\\Roaming"));
    CHECK(folders.programs == fs::path(L"C:\\Programme \u5c0f"));

    ScopedWideEnv chosen(L"JUSPRIN_ORCA_DATADIR", L"C:\\Users\\Jos\u00e9\\Orca");
    CHECK(installed_app_folder({}, fs::path(), "JUSPRIN_ORCA_DATADIR") == fs::path(L"C:\\Users\\Jos\u00e9\\Orca"));
}

TEST_CASE("a command is found in a PATH folder whose name is not ASCII", "[app_folders][mcp_setup]")
{
    const fs::path folder = fs::temp_directory_path() / L"jusprin-path-test" / L"Jos\u00e9 bin";
    fs::remove_all(folder.parent_path());
    fs::create_directories(folder);
    std::ofstream(folder / L"fakecli.exe").put('x');
    ScopedWideEnv path(L"PATH", folder.c_str());
    CHECK(Mcp::command_on_path("fakecli") == (folder / L"fakecli.exe").u8string());
    fs::remove_all(folder.parent_path());
}
#endif

TEST_CASE("another app's folder is the first of its folders that is there, unless a variable names one", "[app_folders]")
{
    const fs::path root = fs::temp_directory_path() / "jusprin-app-folders-test";
    fs::remove_all(root);
    const fs::path portable = root / "portable", usual = root / "usual", fallback = root / "default";
    {
        ScopedEnv unset("JUSPRIN_ORCA_DATADIR", std::nullopt);
        CHECK(installed_app_folder({portable, usual}, fallback, "JUSPRIN_ORCA_DATADIR") == fallback);
        fs::create_directories(usual);
        CHECK(installed_app_folder({portable, usual}, fallback, "JUSPRIN_ORCA_DATADIR") == usual);
        fs::create_directories(portable);
        CHECK(installed_app_folder({portable, usual}, fallback, "JUSPRIN_ORCA_DATADIR") == portable);
    }
    {
        ScopedEnv chosen("JUSPRIN_ORCA_DATADIR", "/fixtures/orca");
        CHECK(installed_app_folder({portable, usual}, fallback, "JUSPRIN_ORCA_DATADIR") == fs::u8path("/fixtures/orca"));
    }
#ifndef _WIN32
    {
        ScopedEnv none("JUSPRIN_ORCA_DATADIR", "");
        CHECK(installed_app_folder({portable, usual}, fallback, "JUSPRIN_ORCA_DATADIR").empty());
    }
#endif
    fs::remove_all(root);
}

TEST_CASE("OrcaSlicer is looked for in a portable copy and in each Flatpak as well as in its default folder", "[app_folders]")
{
    UserFolders folders;
    folders.home     = fs::u8path("/home/alex");
    folders.app_data = fs::u8path("/home/alex/.config");
    folders.programs = fs::u8path("C:/Program Files");
    const std::vector<fs::path> found = orca_data_folders(folders);
#ifdef _WIN32
    CHECK(found == std::vector<fs::path>{fs::u8path("C:/Program Files") / "OrcaSlicer" / "data_dir", folders.app_data / "OrcaSlicer"});
#elif defined(__APPLE__)
    CHECK(found == std::vector<fs::path>{folders.app_data / "OrcaSlicer"});
#else
    CHECK(found == std::vector<fs::path>{folders.app_data / "OrcaSlicer",
                                         fs::path("/home/alex/.var/app/com.orcaslicer.OrcaSlicer/config/OrcaSlicer"),
                                         fs::path("/home/alex/.var/app/io.github.orcaslicer.OrcaSlicer/config/OrcaSlicer"),
                                         fs::path("/home/alex/.var/app/io.github.softfever.OrcaSlicer/config/OrcaSlicer")});
#endif
}

TEST_CASE("v1's folder is v1's default whatever folder JusPrin 2 runs on", "[v1_import][app_folders]")
{
    CHECK(V1Import::v1_folder() == default_app_folder("JusPrin"));
}

// The two checks below read JusPrin's own source for ways of handling text that
// go wrong on Windows (AGENTS.md, Text from outside). A third, for
// wxString::ToStdString(), runs in the build: CheckWxStringConversions.cmake.
template<class Check> void for_each_source_file(Check check)
{
    const fs::path root = fs::u8path(JUSPRIN_SOURCE_DIR) / "src" / "slic3r" / "GUI" / "JusPrin";
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        const std::string ext = entry.path().extension().u8string();
        if (!entry.is_regular_file() || (ext != ".cpp" && ext != ".hpp" && ext != ".h"))
            continue;
        std::ifstream file(entry.path());
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        check(entry.path().lexically_relative(root).generic_u8string(), text);
    }
}

std::string listed(const std::vector<std::string>& lines)
{
    std::string all;
    for (const std::string& line : lines)
        all += line + "\n";
    return all;
}

// JUSPRIN-APP-2E/2G: on Windows a std::filesystem::path made from narrow text
// reads it in the system code page, but JusPrin's text is UTF-8, so a data
// folder under C:\Users\Usuário became C:\Users\UsuÃ¡rio and every project save
// failed. JusPrin's code makes paths from text with u8path; this guards the
// explicit form. A narrow string passed where a path is expected converts the
// same wrong way and is not caught here.
TEST_CASE("JusPrin's code makes std::filesystem paths from text with u8path", "[app_folders][utf8]")
{
    // Each builds the path from the platform's own string type (UTF-16 on
    // Windows), or runs only where narrow text is UTF-8.
    const std::vector<std::pair<std::string, std::string>> allowed{
        {"Mcp/Bridge/main.cpp", "return fs::path(value);"},
        {"Mcp/Bridge/main.cpp", "return fs::path(buffer);"},
        {"Mcp/McpCatalog.cpp", "fs::path(directory) / filename"},
        {"Shell/GcodeHistoryRecorder.cpp", "std::filesystem::path(sent.wstring())"},
        {"Shell/ShellController.cpp", "std::filesystem::path(file.wstring())"},
        {"Shell/ShellController.cpp", "std::filesystem::path(file.string())"}, // the #else of _WIN32
        {"Support/AppFolders.cpp", "return fs::path(value);"},
        {"Support/SentryClient.cpp", "std::filesystem::path(boost::dll::program_location().native())"},
    };
    const std::regex std_path(R"(std::filesystem::path\()");
    const std::regex fs_path(R"((^|[^\w:])fs::path\()");
    const std::regex harmless(R"(^\s*(\)|L"|"|const\b))");
    std::vector<std::string> found;
    for_each_source_file([&](const std::string& relative, const std::string& text) {
        const bool fs_is_std = text.find("namespace fs = std::filesystem") != std::string::npos;
        std::istringstream lines(text);
        std::string line;
        for (int number = 1; std::getline(lines, line); ++number) {
            std::vector<std::smatch> calls;
            for (auto it = std::sregex_iterator(line.begin(), line.end(), std_path); it != std::sregex_iterator(); ++it)
                calls.push_back(*it);
            if (fs_is_std)
                for (auto it = std::sregex_iterator(line.begin(), line.end(), fs_path); it != std::sregex_iterator(); ++it)
                    calls.push_back(*it);
            for (const std::smatch& call : calls) {
                const std::string rest = call.suffix().str();
                if (std::regex_search(rest, harmless, std::regex_constants::match_continuous))
                    continue;
                const bool ok = std::any_of(allowed.begin(), allowed.end(), [&](const auto& item) {
                    return item.first == relative && line.find(item.second) != std::string::npos;
                });
                if (!ok)
                    found.push_back(relative + ":" + std::to_string(number) + ": " + line);
            }
        }
    });
    INFO("Use std::filesystem::u8path for UTF-8 text, or the platform's own string type:\n" + listed(found));
    CHECK(found.empty());
}

// On Windows std::error_code::message() is in the system's code page, so an
// accented letter in it cannot go into JSON, and wxString::FromUTF8() makes the
// whole message empty. system_message() gives the same words in UTF-8. Boost's
// error codes already do, so only the standard library's are looked for: a
// variable declared as one in the same file, or the code() of an exception.
TEST_CASE("JusPrin's code reads the system's error messages with system_message", "[app_folders][utf8]")
{
    const auto undecoded = [](const std::string& text) {
        std::set<std::string> names;
        const std::regex declared(R"(std::error_code&?\s+(\w+))");
        for (auto it = std::sregex_iterator(text.begin(), text.end(), declared); it != std::sregex_iterator(); ++it)
            names.insert((*it)[1].str());
        const std::regex message(R"((\w+|code\(\))\.message\(\))");
        std::vector<std::string> lines;
        std::istringstream all(text);
        std::string line;
        for (int number = 1; std::getline(all, line); ++number)
            for (auto it = std::sregex_iterator(line.begin(), line.end(), message); it != std::sregex_iterator(); ++it)
                if ((*it)[1] == "code()" || names.count((*it)[1].str()) != 0)
                    lines.push_back(std::to_string(number) + ": " + line);
        return lines;
    };
    // What it looks for, and what it leaves alone.
    CHECK(undecoded("std::error_code ec;\nfail(ec.message());").size() == 1);
    CHECK(undecoded("fail(error.code().message());").size() == 1);
    CHECK(undecoded("boost::system::error_code ec;\nfail(ec.message());").empty());
    CHECK(undecoded("std::error_code ec;\nfail(system_message(ec));").empty());

    std::vector<std::string> found;
    for_each_source_file([&](const std::string& relative, const std::string& text) {
        if (relative == "Support/Files.cpp") // system_message() itself
            return;
        for (const std::string& line : undecoded(text))
            found.push_back(relative + ":" + line);
    });
    INFO("Use system_message() (Support/Files.hpp):\n" + listed(found));
    CHECK(found.empty());
}
