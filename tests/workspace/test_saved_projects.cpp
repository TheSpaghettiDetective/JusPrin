// The list of saved projects Home and the File menu show, read from a store
// a released build wrote (tests/data/jusprin_project_store).

#include "slic3r/GUI/JusPrin/Workspace/ProjectVersionStore.hpp"
#include "slic3r/GUI/JusPrin/Workspace/SavedProjects.hpp"

#include "test_utils.hpp"

#include <catch2/catch_all.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace Slic3r::GUI::JusPrin::Workspace;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path released_project()
{
    const fs::path release = fs::path(JUSPRIN_SOURCE_DIR) / "tests" / "data" / "jusprin_project_store" / "2.0.0";
    for (const auto& entry : fs::directory_iterator(release))
        if (entry.is_directory())
            return entry.path();
    throw std::runtime_error("no saved project in " + release.string());
}

json read_json(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return json::parse(file);
}

void write_json(const fs::path& path, const json& value)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << value.dump();
}

fs::path manifest_of(const fs::path& project)
{
    return project / "versions" / read_json(project / "HEAD").at("current").get<std::string>() / "manifest.json";
}

// The projects folder of an app that saved some projects.
struct ProjectsFolder
{
    ScopedTemporaryDir directory{"saved-projects"};
    fs::path           root{fs::u8path(directory.string()) / "projects"};

    ProjectsFolder() { fs::create_directories(root); }

    fs::path add(const std::string& id, const std::string& name, const std::string& saved_at)
    {
        const fs::path project = root / id;
        fs::copy(released_project(), project, fs::copy_options::recursive);
        json document = read_json(project / "current-state.json");
        document["state"]["project"]["projectId"] = id;
        write_json(project / "current-state.json", document);
        json manifest = read_json(manifest_of(project));
        manifest["projectName"] = name;
        manifest["createdAt"]   = saved_at;
        write_json(manifest_of(project), manifest);
        return project;
    }

    // Every file with when it was written.
    std::map<std::string, fs::file_time_type> files() const
    {
        std::map<std::string, fs::file_time_type> found;
        for (const auto& entry : fs::recursive_directory_iterator(root))
            if (entry.is_regular_file())
                found.emplace(entry.path().string(), entry.last_write_time());
        return found;
    }
};

// Stands in for the GUI thread's event queue.
class Events
{
public:
    SavedProjectList::Post post()
    {
        return [this](std::function<void()> call) {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_calls.push_back(std::move(call));
            m_came.notify_all();
        };
    }
    // Runs the next call; false when none comes.
    bool run_next(std::chrono::milliseconds wait = std::chrono::seconds(20))
    {
        std::function<void()> call;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (!m_came.wait_for(lock, wait, [this] { return !m_calls.empty(); }))
                return false;
            call = std::move(m_calls.front());
            m_calls.pop_front();
        }
        call();
        return true;
    }

private:
    std::mutex                        m_mutex;
    std::condition_variable           m_came;
    std::deque<std::function<void()>> m_calls;
};

std::vector<std::string> names(const SavedProjectList& list)
{
    std::vector<std::string> result;
    for (const SavedProject& project : list.contents()->projects)
        result.push_back(project.name);
    return result;
}

} // namespace

TEST_CASE("the saved projects are listed newest first once they have been read in the background", "[SavedProjects]")
{
    ProjectsFolder folder;
    folder.add("p-old", "Old", "2026-01-01T00:00:00Z");
    folder.add("p-new", "New", "2026-02-01T00:00:00Z");
    Events           events;
    int              changes = 0;
    SavedProjectList list(folder.root, events.post(), [&changes] { ++changes; });

    list.refresh();
    // refresh() left the reading to its thread: nothing is known until its
    // result is taken.
    CHECK_FALSE(list.contents());

    REQUIRE(events.run_next());
    REQUIRE(list.contents());
    CHECK(names(list) == std::vector<std::string>{"New", "Old"});
    CHECK(changes == 1);
    const SavedProject& newest = list.contents()->projects.front();
    CHECK(newest.id == "p-new");
    CHECK(newest.updated_at == "2026-02-01T00:00:00Z");
    CHECK(newest.thumbnail_url.rfind("data:image/png;base64,", 0) == 0);
    CHECK(newest.gcodes.has_value());
}

TEST_CASE("listing the saved projects writes nothing and needs no project's lock", "[SavedProjects]")
{
    ProjectsFolder folder;
    folder.add("p-open", "Open in a window", "2026-01-01T00:00:00Z");
    // Holds the lock, as the window the project is open in does.
    const ProjectVersionStore open(folder.root, "p-open");
    const auto                before = folder.files();
    Events                    events;
    SavedProjectList          list(folder.root, events.post(), [] {});

    list.read_now();

    CHECK(names(list) == std::vector<std::string>{"Open in a window"});
    CHECK(folder.files() == before);
}

TEST_CASE("a listed project can be opened and saved while the list is read", "[SavedProjects]")
{
    ProjectsFolder folder;
    folder.add("p-1", "Part", "2026-01-01T00:00:00Z");
    Events            events;
    SavedProjectList  list(folder.root, events.post(), [] {});
    std::atomic<bool> stop{false};
    // Another list, so every read opens the files again.
    std::thread reader([&] {
        while (!stop) {
            Events           unused;
            SavedProjectList again(folder.root, unused.post(), [] {});
            again.read_now();
        }
    });
    std::string failure;
    try {
        ProjectVersionStore store(folder.root, "p-1");
        for (int save = 0; save < 200; ++save) {
            json document          = json::parse(store.current_document());
            document["docRevision"] = 1000 + save;
            store.publish_document(document.dump());
        }
    } catch (const std::exception& error) {
        failure = error.what();
    }
    stop = true;
    reader.join();
    CHECK(failure == "");
}

TEST_CASE("a later read tells only when the list is different", "[SavedProjects]")
{
    ProjectsFolder folder;
    const fs::path part = folder.add("p-1", "Part", "2026-01-01T00:00:00Z");
    Events           events;
    int              changes = 0;
    SavedProjectList list(folder.root, events.post(), [&changes] { ++changes; });
    list.read_now();
    REQUIRE(changes == 1);

    SECTION("nothing changed")
    {
        list.refresh();
        REQUIRE(events.run_next());
        CHECK(changes == 1);
    }
    SECTION("a project was added")
    {
        folder.add("p-2", "Second", "2026-02-01T00:00:00Z");
        list.refresh();
        REQUIRE(events.run_next());
        CHECK(changes == 2);
        CHECK(names(list) == std::vector<std::string>{"Second", "Part"});
    }
    SECTION("a project is gone")
    {
        fs::remove_all(part);
        list.refresh();
        REQUIRE(events.run_next());
        CHECK(changes == 2);
        CHECK(names(list).empty());
    }
    SECTION("a project got another picture")
    {
        const std::string version = read_json(part / "HEAD").at("current").get<std::string>();
        write_preview(part, version, "\x89PNG\r\n\x1a\n another");
        list.refresh();
        REQUIRE(events.run_next());
        CHECK(changes == 2);
        CHECK(list.contents()->projects.front().thumbnail_url == saved_preview(part, version));
    }
}

TEST_CASE("a project that cannot be read is left out and comes back once it can", "[SavedProjects]")
{
    ProjectsFolder folder;
    folder.add("p-1", "Whole", "2026-01-01T00:00:00Z");
    const fs::path damaged = folder.add("p-2", "Damaged", "2026-02-01T00:00:00Z");
    const json     head    = read_json(damaged / "HEAD");
    std::ofstream(damaged / "HEAD", std::ios::binary | std::ios::trunc) << "{";
    Events           events;
    SavedProjectList list(folder.root, events.post(), [] {});

    list.read_now();
    CHECK(names(list) == std::vector<std::string>{"Whole"});
    CHECK_FALSE(list.contents()->unreadable);

    write_json(damaged / "HEAD", head);
    list.read_now();
    CHECK(names(list) == std::vector<std::string>{"Damaged", "Whole"});
}

TEST_CASE("a project that never held a model has no card", "[SavedProjects]")
{
    ProjectsFolder folder;
    const fs::path project  = folder.add("p-1", "Empty", "2026-01-01T00:00:00Z");
    json           manifest = read_json(manifest_of(project));
    manifest["objects"]     = json::array();
    write_json(manifest_of(project), manifest);
    Events           events;
    SavedProjectList list(folder.root, events.post(), [] {});

    list.read_now();
    CHECK(names(list).empty());
    CHECK_FALSE(any_saved_project(folder.root));

    folder.add("p-2", "Part", "2026-01-01T00:00:00Z");
    CHECK(any_saved_project(folder.root));
}

TEST_CASE("no projects folder lists nothing, and a file in its place says why", "[SavedProjects]")
{
    ProjectsFolder folder;
    fs::remove(folder.root);
    Events           events;
    SavedProjectList list(folder.root, events.post(), [] {});
    list.read_now();
    CHECK(names(list).empty());
    CHECK_FALSE(list.contents()->unreadable);

    std::ofstream(folder.root) << "not a folder";
    list.read_now();
    REQUIRE(list.contents()->unreadable);
    CHECK(list.contents()->unreadable->path1() == folder.root);
}

TEST_CASE("a list that is gone takes no result", "[SavedProjects]")
{
    ProjectsFolder folder;
    folder.add("p-1", "Part", "2026-01-01T00:00:00Z");
    Events events;
    int    changes = 0;
    {
        SavedProjectList list(folder.root, events.post(), [&changes] { ++changes; });
        list.refresh();
        // Left while its read is running or its result is on the way.
    }
    events.run_next(std::chrono::milliseconds(500));
    CHECK(changes == 0);
}
