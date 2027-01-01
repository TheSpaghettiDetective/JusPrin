#include "SavedProjects.hpp"

#include "ProjectVersionStore.hpp"
#include "StoredFormat.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "slic3r/GUI/JusPrin/Agent/ProjectStateDocument.hpp"
#include "slic3r/GUI/JusPrin/Support/Base64.hpp"
#include "slic3r/GUI/JusPrin/Support/ErrorReport.hpp"
#include "slic3r/GUI/JusPrin/Support/Files.hpp"

#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace Slic3r::GUI::JusPrin::Workspace {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxPreviewBytes = 2 * 1024 * 1024;
constexpr const char* kPngDataUrl      = "data:image/png;base64,";

fs::path preview_path(const fs::path& project) { return project / "preview.json"; }

// Windows refuses to replace a file another thread is reading, so a picture
// is not written while one is read.
std::mutex& preview_files()
{
    static std::mutex files;
    return files;
}

// The picture inside the .3mf a project was opened from. Reading it can take
// minutes when a cloud drive has to fetch the file first.
std::string source_preview(const std::string& source)
{
    const fs::path  path = fs::u8path(source);
    std::error_code error;
    if (path.extension() != ".3mf" || !fs::is_regular_file(path, error))
        return {};
    std::string png = bbs_3mf_get_thumbnail(source.c_str());
    if (png.size() < 8 || png.size() > kMaxPreviewBytes || png.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) != 0)
        return {};
    return png;
}

// What tells that a project's files changed since they were read.
struct Stamp
{
    struct File
    {
        bool               exists{false};
        std::uintmax_t     size{0};
        fs::file_time_type written;

        bool operator==(const File& other) const { return exists == other.exists && size == other.size && written == other.written; }
    };
    std::array<File, 4> files;

    bool operator==(const Stamp& other) const { return files == other.files; }
};

Stamp stamp_of(const fs::path& project)
{
    Stamp       stamp;
    std::size_t index = 0;
    for (const char* name : {"HEAD", "current-state.json", "preview.json", "chat-restore.pending.json"}) {
        Stamp::File&   file = stamp.files[index++];
        const fs::path path = project / name;
        if (!fs::exists(path))
            continue;
        file = {true, fs::file_size(path), fs::last_write_time(path)};
    }
    return stamp;
}

// Nothing for a folder that is no project with a card.
std::optional<SavedProject> read_project(const fs::path& folder)
{
    const std::optional<ProjectVersionStore::Summary> summary = ProjectVersionStore::read_summary(folder);
    if (!summary)
        return std::nullopt;
    const ProjectVersionStore::Version& version = summary->version;
    SavedProject project;
    project.id          = folder.filename().u8string();
    project.name        = !version.project_name.empty() ? version.project_name : fs::u8path(version.source_path).stem().u8string();
    project.updated_at  = version.created_at;
    project.source_path = version.source_path;
    project.store_path  = folder.u8string();
    project.version     = version.id;
    Agent::ProjectStateDocument document;
    if (document.load(summary->document) == Agent::ProjectStateDocument::LoadResult::Loaded)
        project.gcodes = document.gcode_records();
    try {
        project.thumbnail_url = saved_preview(folder, version.id);
    } catch (const std::exception& error) {
        // A damaged preview must not hide an otherwise healthy local project
        // from Home.
        BOOST_LOG_TRIVIAL(warning) << "Local project preview unavailable: " << error.what();
    }
    return project;
}

} // namespace

std::vector<fs::path> project_folders(const fs::path& root, std::error_code& error)
{
    std::vector<fs::path> folders;
    // exists() clears the error for a path that is not there; is_directory()
    // reports it as an error.
    if (!fs::exists(root, error) && !error)
        return folders;
    fs::directory_iterator it(root, error);
    for (const fs::directory_iterator end; !error && it != end; it.increment(error))
        folders.push_back(it->path());
    return folders;
}

bool any_saved_project(const fs::path& root)
{
    std::error_code error;
    const std::vector<fs::path> folders = project_folders(root, error);
    return std::any_of(folders.begin(), folders.end(), [](const fs::path& folder) {
        try {
            return ProjectVersionStore::held_model(folder);
        } catch (const std::exception& unreadable) {
            // A project folder that cannot be read is skipped, as in the list.
            BOOST_LOG_TRIVIAL(warning) << "Managed project unavailable: " << folder.u8string() << ": " << unreadable.what();
            return false;
        }
    });
}

std::string saved_preview(const fs::path& project, const std::string& version)
{
    const std::lock_guard<std::mutex> lock(preview_files());
    std::ifstream file(preview_path(project), std::ios::binary);
    if (!file) return {};
    const auto saved = nlohmann::json::parse(file, nullptr, false);
    if (!saved.is_object() || !saved.contains("version") || !saved["version"].is_string() ||
        !saved.contains("url") || !saved["url"].is_string() || saved["version"] != version)
        return {};
    const std::string url = saved["url"].get<std::string>();
    return url.size() <= (kMaxPreviewBytes * 4 / 3 + 64) && url.rfind(kPngDataUrl, 0) == 0 ? url : std::string();
}

void write_preview(const fs::path& project, const std::string& version, const std::string& png)
{
    if (png.empty() || png.size() > kMaxPreviewBytes)
        return;
    const std::string content   = nlohmann::json{{"version", version}, {"url", kPngDataUrl + base64_encode(png)}}.dump();
    const fs::path    temporary = project / ("preview-" + ProjectVersionStore::new_id() + ".tmp");
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file << content;
        file.flush();
        if (!file) throw std::runtime_error("Could not write local project preview");
    }
    const std::lock_guard<std::mutex> lock(preview_files());
    std::error_code error;
#ifdef _WIN32
    fs::remove(preview_path(project), error);
    error.clear();
#endif
    fs::rename(temporary, preview_path(project), error);
    if (error) {
        fs::remove(temporary);
        throw std::runtime_error("Could not publish local project preview: " + system_message(error));
    }
}

void copy_preview(const fs::path& project, const fs::path& copy)
{
    const std::lock_guard<std::mutex> lock(preview_files());
    if (fs::exists(preview_path(project)))
        fs::copy_file(preview_path(project), preview_path(copy));
}

void delete_saved_project(const fs::path& root, const std::string& id)
{
    ProjectVersionStore project(root, id);
    // Windows deletes no file another thread is reading, and the list's
    // thread reads the pictures.
    const std::lock_guard<std::mutex> lock(preview_files());
    project.delete_project();
}

struct SavedProjectList::Result
{
    Contents      contents;
    std::uint64_t serial{0};     // reads in the order they were made
    std::uint64_t generation{0}; // moves when a read finds the list different
};

// Keeps each project as it was read, so a later read opens only what changed.
struct SavedProjectList::Reader
{
    struct Kept
    {
        std::optional<Stamp>        stamp; // nothing when the folder could not be read
        std::optional<SavedProject> project;
    };

    fs::path                    root;
    std::map<std::string, Kept> kept; // by folder name
    std::error_code             listing;
    std::uint64_t               serial{0};
    std::uint64_t               generation{0};

    Result read(const std::atomic<bool>& cancelled)
    {
        std::error_code             error;
        const std::vector<fs::path> folders = project_folders(root, error);
        if (error != listing) {
            listing = error;
            ++generation;
        }
        Result result;
        result.serial = ++serial;
        if (error) {
            BOOST_LOG_TRIVIAL(error) << "Local projects could not be listed: " << root.u8string() << ": " << system_message(error);
            result.contents.unreadable.emplace("The local projects folder could not be read", root, error);
            result.generation = generation;
            return result;
        }
        std::map<std::string, Kept> before;
        before.swap(kept);
        for (const fs::path& folder : folders) {
            if (cancelled)
                break;
            const std::string id = folder.filename().u8string();
            const auto        old = before.find(id);
            Kept              now;
            try {
                now.stamp = stamp_of(folder);
                if (old != before.end() && old->second.stamp && *old->second.stamp == *now.stamp) {
                    kept.emplace(id, std::move(old->second));
                    before.erase(old);
                    continue;
                }
                now.project = read_project(folder);
            } catch (const ChatRestoreInterrupted&) {
                // Nothing recovers such a project yet, so it stays off Home.
                report_unexpected_error("listing the saved projects", describe_current_exception());
            } catch (const std::exception& unavailable) {
                // One project that cannot be read is left out, not the whole
                // list, and is tried again by the next read.
                now.stamp.reset();
                BOOST_LOG_TRIVIAL(warning) << "Managed project unavailable: " << folder.u8string() << ": " << unavailable.what();
            }
            const bool had_card = old != before.end() && old->second.project;
            if (had_card || now.project)
                ++generation;
            if (old != before.end())
                before.erase(old);
            kept.emplace(id, std::move(now));
        }
        // What is left was in the folder before and is gone.
        if (std::any_of(before.begin(), before.end(), [](const auto& gone) { return gone.second.project.has_value(); }))
            ++generation;
        for (const auto& [id, entry] : kept)
            if (entry.project)
                result.contents.projects.push_back(*entry.project);
        std::sort(result.contents.projects.begin(), result.contents.projects.end(),
                  [](const SavedProject& a, const SavedProject& b) { return a.updated_at > b.updated_at; });
        result.generation = generation;
        return result;
    }
};

// Outlives the list while a read is running: a read waiting for a disk cannot
// be stopped, so closing the app does not wait for it.
struct SavedProjectList::Shared
{
    std::mutex        reading; // held through a read
    Reader            reader;
    std::mutex        handover; // held to post a result, and to cancel
    std::atomic<bool> cancelled{false};
    Post              post;

    // Once cancel() has returned nothing is posted any more, so the app a
    // post would go to may be gone.
    void hand_over(std::function<void()> call)
    {
        const std::lock_guard<std::mutex> lock(handover);
        if (!cancelled)
            post(std::move(call));
    }
    void cancel()
    {
        const std::lock_guard<std::mutex> lock(handover);
        cancelled = true;
    }
};

SavedProjectList::SavedProjectList(fs::path root, Post post, std::function<void()> changed)
    : m_shared(std::make_shared<Shared>()), m_changed(std::move(changed))
{
    m_shared->reader.root = std::move(root);
    m_shared->post        = std::move(post);
}

SavedProjectList::~SavedProjectList() { m_shared->cancel(); }

void SavedProjectList::refresh()
{
    if (m_reading) {
        m_read_again = true;
        return;
    }
    m_reading = true;
    std::thread(reported("reading the saved projects", [this, shared = m_shared] {
        // A failure goes to the GUI thread's handler with the read's end, so
        // the next refresh still reads.
        std::exception_ptr failure;
        Result             result;
        try {
            const std::lock_guard<std::mutex> lock(shared->reading);
            const auto                        start = std::chrono::steady_clock::now();
            result = shared->reader.read(shared->cancelled);
            const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            BOOST_LOG_TRIVIAL(info) << "Read the list of " << result.contents.projects.size() << " saved projects in " << took << " ms";
        } catch (...) {
            failure = std::current_exception();
        }
        shared->hand_over([this, shared, failure, result = std::move(result)]() mutable {
            if (shared->cancelled)
                return;
            m_reading = false;
            if (std::exchange(m_read_again, false))
                refresh();
            if (failure)
                std::rethrow_exception(failure);
            apply(std::move(result));
        });
    })).detach();
}

void SavedProjectList::read_now()
{
    Result result;
    {
        const std::lock_guard<std::mutex> lock(m_shared->reading);
        result = m_shared->reader.read(m_shared->cancelled);
    }
    apply(std::move(result));
}

void SavedProjectList::apply(Result result)
{
    // read_now() may have overtaken a read that was still on its way here.
    if (result.serial < m_applied)
        return;
    m_applied          = result.serial;
    const bool changed = !m_contents || result.generation != m_generation;
    m_generation       = result.generation;
    m_contents         = std::move(result.contents);
    read_missing_pictures();
    if (changed && m_changed)
        m_changed();
}

// A project never drawn on this computer has no picture of its own. The one
// in the .3mf it was opened from keeps its card useful until the project is
// next opened. Apart from the list, which does not wait for it, and one file
// after another: OrcaSlicer's worker threads, which slicing needs, are not
// held by a file that a cloud drive is fetching.
void SavedProjectList::read_missing_pictures()
{
    if (m_reading_pictures)
        return;
    struct Missing
    {
        fs::path    folder;
        std::string version;
        std::string source;
    };
    std::vector<Missing> missing;
    for (const SavedProject& project : m_contents->projects)
        if (project.thumbnail_url.empty() && !project.version.empty() && !project.source_path.empty() &&
            m_pictures_looked_for.insert(project.id + '/' + project.version).second)
            missing.push_back({fs::u8path(project.store_path), project.version, project.source_path});
    if (missing.empty())
        return;
    m_reading_pictures = true;
    std::thread(reported("reading the saved projects' pictures", [this, shared = m_shared, missing = std::move(missing)] {
        for (const Missing& one : missing) {
            if (shared->cancelled)
                return;
            try {
                write_preview(one.folder, one.version, source_preview(one.source));
            } catch (const std::exception& error) {
                BOOST_LOG_TRIVIAL(warning) << "Local project preview unavailable: " << error.what();
            }
        }
        // The pictures are files of their projects now, which a read finds.
        shared->hand_over([this, shared] {
            if (shared->cancelled)
                return;
            m_reading_pictures = false;
            refresh();
        });
    })).detach();
}

} // namespace Slic3r::GUI::JusPrin::Workspace
