#pragma once

// The saved projects as Home and the File menu list them.
//
// Reading them takes as long as the disk needs: many projects, a slow disk,
// or an original .3mf a cloud drive has to fetch first. On the GUI thread
// that froze the window, and once it froze for a minute at startup WebView2
// gave up on the AI panel and Home ("Invalid window handle", 2.1.2 to 2.1.6).
// So the list is read on its own thread and kept in memory, and whoever shows
// it shows what was read last. How the result gets back, and how a read ends
// when the app closes, follow Bambu Studio's reading of its recent files'
// thumbnails (FileHistory::LoadThumbnailsAsync, its commit 52e1df3c).

#include "slic3r/GUI/JusPrin/Agent/ManufacturingHistory.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <vector>

namespace Slic3r::GUI::JusPrin::Workspace {

struct SavedProject
{
    std::string id;
    std::string name;
    std::string updated_at;
    std::string source_path;
    std::string store_path;
    std::string version; // the latest one, which the picture shows
    std::string thumbnail_url;
    // The G-code that left the project, for a status that does not open
    // it. Nothing when the document is one this build does not read.
    std::optional<std::vector<Agent::GcodeRecord>> gcodes;
};

// The folders in the projects folder, or `error` when that folder exists but
// cannot be listed (its permissions, a storage fault): callers say so rather
// than treat it as holding no projects. No projects folder yet is a new
// installation with none.
std::vector<std::filesystem::path> project_folders(const std::filesystem::path& root, std::error_code& error);

// Whether any project was ever saved. Reads no further than the first one.
bool any_saved_project(const std::filesystem::path& root);

// Home's picture of `version`, kept beside the project; empty when there is
// none for that version.
std::string saved_preview(const std::filesystem::path& project, const std::string& version);
void        write_preview(const std::filesystem::path& project, const std::string& version, const std::string& png);
// Gives `copy`, made from `project`, its picture; nothing when it has none.
void        copy_preview(const std::filesystem::path& project, const std::filesystem::path& copy);

// Deletes a saved project that is not open here. Throws ProjectOpenElsewhere
// while another window has it open, and then nothing is deleted.
void delete_saved_project(const std::filesystem::path& root, const std::string& id);

// The list, kept in memory. Every member is called on one thread, the GUI's.
class SavedProjectList
{
public:
    // Runs a call on that thread, later.
    using Post = std::function<void(std::function<void()>)>;

    struct Contents
    {
        std::vector<SavedProject> projects; // newest first
        // Why there are none, when the projects folder itself could not be
        // read. A project in it that cannot be read is only left out.
        std::optional<std::filesystem::filesystem_error> unreadable;
    };

    // `changed` is called after a read that found the list different.
    SavedProjectList(std::filesystem::path root, Post post, std::function<void()> changed);
    ~SavedProjectList();
    SavedProjectList(const SavedProjectList&) = delete;
    SavedProjectList& operator=(const SavedProjectList&) = delete;

    // Reads the projects that changed since the last read, on another thread.
    // Returns at once. While a read runs, one more follows it.
    void refresh();
    // Nothing until the first read has finished.
    const std::optional<Contents>& contents() const { return m_contents; }
    // Reads them now, on this thread. For the tests, which change the folder
    // and look at the list next; the app never waits for it.
    void read_now();

private:
    struct Reader;
    struct Result;
    struct Shared;

    void apply(Result result);
    void read_missing_pictures();

    std::shared_ptr<Shared>   m_shared;
    std::function<void()>     m_changed;
    std::optional<Contents>   m_contents;
    std::uint64_t             m_generation{0};
    std::uint64_t             m_applied{0};
    bool                      m_reading{false};
    bool                      m_read_again{false};
    bool                      m_reading_pictures{false};
    // The project versions whose picture was looked for in the original file.
    std::set<std::string>     m_pictures_looked_for;
};

} // namespace Slic3r::GUI::JusPrin::Workspace
