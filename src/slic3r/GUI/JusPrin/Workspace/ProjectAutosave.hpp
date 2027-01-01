#pragma once

#include "ProjectVersionStore.hpp"
#include "SavedProjects.hpp"
#include "slic3r/GUI/JusPrin/Workspace/Workspace.hpp"

#include <chrono>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <wx/string.h>

namespace Slic3r::GUI {
class Plater;
}

namespace Slic3r::GUI::JusPrin::Agent {
class ProjectPersistence;
}

namespace Slic3r::GUI::JusPrin::Workspace {

// Makes a folder named `probe` and removes it again. A writer that gives no
// reason when its folder refuses it, such as OrcaSlicer's 3MF writer or a
// file stream, can be preceded by this: std::filesystem throws the system's
// own code and the path.
void probe_writable(const std::filesystem::path& probe);

// Owns the one writer and schedules snapshots of the current Orca model.
// All methods except the private publish worker run on the GUI thread.
// A save the system refuses throws SaveRefused, from whichever call met it,
// with the projects folder and the system's reason: the person's to fix.
// Any other failure of a save is ours and travels up as it was thrown.
class ProjectAutosave
{
public:
    enum class State { Saving, Saved, Failed };
    using ManagedProject = SavedProject;

    ProjectAutosave(Plater& plater, Agent::ProjectPersistence& persistence, IWorkspace& workspace,
                    std::filesystem::path root);
    ~ProjectAutosave();
    ProjectAutosave(const ProjectAutosave&) = delete;
    ProjectAutosave& operator=(const ProjectAutosave&) = delete;

    void tick();
    bool save_now();
    void ensure_current_preview();
    State state() const { return m_state; }
    std::string project_name() const;
    // Why the last save failed, until a save succeeds. For a refusal it is
    // the SaveRefused text.
    const std::string& error() const { return m_error; }
    const std::string& warning() const { return m_warning; }
    std::uint64_t capture_attempts() const { return m_capture_attempts; }
    std::string current_version() const;
    std::vector<ProjectVersionStore::Version> history();
    // The version to go back to, empty for the blank project, which has none;
    // nothing when the save failed.
    std::optional<std::string> pin_current();
    // For a project being left that nothing was saved for.
    void discard_if_never_saved();
    // While `hold` answers true the periodic probe saves the document but not
    // the model, so a model turn's edits make one version at its end rather
    // than one every quiet second. save_now and pin_current are unaffected.
    void set_capture_hold(std::function<bool()> hold) { m_capture_hold = std::move(hold); }
    bool restore(const std::string& version_id);
    // Restores the version a chat was left on and makes the chat active.
    bool restore_chat(const std::string& version_id, const std::string& conversation_id);
    // The saved projects, newest first, leaving out any that cannot be read;
    // nothing when the projects folder itself cannot be read, and then
    // `unreadable`, when given, says why. This is the list as it was last
    // read, with the open project as it is now: it never waits for the disk
    // to give the others (SavedProjects.hpp). Until projects_read(), only the
    // open project is known.
    std::optional<std::vector<ManagedProject>> projects(std::optional<std::filesystem::filesystem_error>* unreadable = nullptr);
    bool projects_read() const { return m_saved_projects.contents().has_value(); }
    // Reads what changed since in the background; the listener is told when
    // that made the list different.
    void refresh_projects() { m_saved_projects.refresh(); }
    void set_projects_listener(std::function<void()> changed) { m_projects_changed = std::move(changed); }
    // For the tests, which change the folder and look at the list next.
    void read_projects_now() { m_saved_projects.read_now(); }
    // Whether a project was ever saved here.
    bool any_project_saved() const { return any_saved_project(m_root); }
    // A saved project made from `source`, matched by the file's path: the open
    // project first when it came from that file, then the most recently
    // updated. `changed` says whether the file now differs from the one the
    // project was opened from; it is empty when that is not known.
    struct SourceMatch
    {
        std::string id;
        std::string name;
        bool current{false};
        std::optional<bool> changed;
    };
    // Read-only lookup also works when another app instance owns the store lock.
    // Throws ProjectsUnreadable when the projects folder cannot be read:
    // whether the file was opened before is then unknown, which is not "no".
    bool has_local_project_for_source(const std::filesystem::path& source) const;
    std::vector<SourceMatch> projects_for_source(const std::filesystem::path& source) const;
    // The file the open project was opened from, kept with its MD5 from now
    // on, unless one is kept already. A .3mf is recorded on its own: it is
    // the project's file.
    void record_opened_from(const std::filesystem::path& source);
    bool open_managed_project(const std::string& project_id);
    // An open is loading a project. Orca's load lets events through, so a
    // second open, such as the second click of a double-click on Home, can
    // run inside it. That one returns false and does nothing; the open
    // already loading tells how it went, and the caller shows nothing.
    bool opening() const { return m_opening; }
    // Home's menu on a saved project, the open one included. Each returns
    // false or nothing when the project is open in another window, a newer
    // JusPrin saved it or the system refused: open_failure() then says so.
    // Anything else is ours and is thrown.
    bool rename_project(const std::string& project_id, const std::string& name);
    // The new project's id. It starts from the latest version with its chats,
    // and without the earlier versions and the G-code records, which say what
    // left the original.
    std::optional<std::string> duplicate_project(const std::string& project_id, const std::string& name);
    // The open project is replaced by an empty one first, and is not saved.
    bool delete_project(const std::string& project_id);
    // What to tell the person when open_managed_project or one of the three
    // above failed.
    wxString open_failure() const;
    // It failed because a newer JusPrin saved the project.
    bool open_refused_newer() const { return m_open_refused_newer; }
    bool export_copy(const std::filesystem::path& destination);

private:
    // The open project as projects() lists it; nothing while it has no card.
    std::optional<SavedProject> open_project_card();
    // OrcaSlicer's empty project, never saved: it stays in memory. A project
    // is saved once it holds a model, and stays saved from then on.
    bool blank() const;
    bool restore_impl(const std::string& version_id, const std::string& conversation_id);
    void adopt_project();
    // Starts a call open_failure() answers for.
    void forget_open_failure();
    // Keeps what open_failure() says of `error`; false when it is ours.
    bool note_open_failure(const std::exception& error);
    bool capture(bool wait_for_commit);
    bool persist_document(bool wait_for_commit);
    bool settle(bool wait);
    // Before reading the store: an earlier background write the system
    // refused is not this call's to tell; the next save meets the refusal
    // again and says why.
    void settle_before_reading();
    void observe_document_change();
    void fail(const std::string& message);
    // A refusal of the projects folder fails the save and throws SaveRefused;
    // any other file system error fails like any other failure and is
    // rethrown. Call inside the catch block.
    [[noreturn]] void refused(const std::filesystem::filesystem_error& error);
    [[noreturn]] void throw_refused(const std::string& reason, const std::string& refusal);
    void trim_history();
    std::string observed_input() const;

    Plater& m_plater;
    Agent::ProjectPersistence& m_persistence;
    IWorkspace& m_workspace;
    std::filesystem::path m_root;
    std::function<void()> m_projects_changed;
    SavedProjectList m_saved_projects;
    std::unique_ptr<ProjectVersionStore> m_store;
    WorkspaceSubscription m_subscription;
    std::future<void> m_worker;
    enum class WorkerKind { None, Model, Document };
    WorkerKind m_worker_kind{WorkerKind::None};
    std::optional<ProjectVersionStore::Materialization> m_active_materialization;
    std::string m_active_materialization_project;
    std::chrono::steady_clock::time_point m_next_probe;
    std::chrono::steady_clock::time_point m_last_edit;
    std::chrono::steady_clock::time_point m_last_semantic_edit;
    std::optional<std::chrono::steady_clock::time_point> m_first_semantic_edit;
    std::uint64_t m_revision{0};
    std::uint64_t m_event_sequence{0};
    std::uint64_t m_capture_attempts{0};
    std::uint64_t m_committed_semantic_revision{0};
    std::uint64_t m_seen_semantic_revision{0};
    std::uint64_t m_inflight_semantic_revision{0};
    std::string m_last_capture_input;
    std::string m_seen_model_input;
    std::string m_inflight_capture_input;
    std::string m_committed_head;
    std::string m_project_name;
    std::string m_opened_from;
    std::string m_opened_digest;
    State m_state{State::Saving};
    std::string m_error;
    // m_error is a refusal, which tick() leaves out of its run of our failures.
    bool m_error_refused{false};
    // The last failed open refused a project a newer JusPrin saved.
    bool m_open_refused_newer{false};
    // The last failed open found the project open in another JusPrin window,
    // or the system refused it (the folder and the system's reason).
    bool        m_open_refused_elsewhere{false};
    std::string m_open_refusal;
    bool        m_opening{false};
    // The open project is being deleted: replacing it saves nothing.
    bool        m_deleting_open{false};
    std::string m_warning;
    std::function<bool()> m_capture_hold;
};

} // namespace Slic3r::GUI::JusPrin::Workspace
