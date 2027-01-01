#pragma once

// Holds the open project's semantic document: its chats, plan and change log.
// ProjectAutosave saves it in the local project store beside the model's
// versions; attachment bytes live under the same project ID. A 3MF file carries
// none of it.
//
// When OrcaSlicer replaces its project (a new project, an opened file), its
// notice carries a new session number, and the document starts over with a
// fresh identity. Nothing else starts a new project. Reopening a project
// from Home, restoring a version and running a calibration test also replace
// OrcaSlicer's project, but continue this one. GUI-free.

#include "ProjectStateDocument.hpp"
#include "slic3r/GUI/JusPrin/Workspace/Workspace.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace Slic3r::GUI::JusPrin::Agent {

class ProjectPersistence
{
public:
    struct Config
    {
        // The local project store: each project's attachments live in
        // <managed_root>/<project id>. Required unless in_memory.
        std::string managed_root;
        // Injectable for deterministic tests.
        std::function<std::string()> clock; // ISO-8601 UTC timestamp
        std::function<std::string()> uuid;  // opaque unique identifier
        // A conversation about something other than the open project -- the
        // temporary task chat -- keeps everything in memory: nothing it
        // says belongs in this project's archive, and the session is gone
        // when the panel closes. Such an instance follows no project and
        // holds attachment bytes for its own lifetime only.
        bool in_memory{false};
    };

    ProjectPersistence(Workspace::IWorkspace& workspace, Config config);

    ProjectPersistence(const ProjectPersistence&) = delete;
    ProjectPersistence& operator=(const ProjectPersistence&) = delete;

    // Starts the open project's document (call once after construction; later
    // replacements follow OrcaSlicer's notices).
    void attach();

    // Reopening or restoring a saved project replaces OrcaSlicer's project;
    // the caller then adopts the saved document.
    void during_managed_restore(const std::function<void()>& operation);
    // An OrcaSlicer calibration generator starts its own new project; run
    // here, that continues this project instead: the document (identity,
    // chats, setup) is kept, nothing is told it was replaced, and version
    // history goes on in the same store.
    void continuing_project(const std::function<void()>& operation);

    ProjectStateDocument&       document() { return m_document; }
    const ProjectStateDocument& document() const { return m_document; }

    // An id no project has yet.
    std::string new_project_id() const { return "p-" + m_config.uuid(); }
    // The configured clock, for consumers stamping document entries.
    std::string timestamp() const { return m_config.clock(); }

    // Fired after the document has been replaced; the consumer must rebuild
    // everything it derived from the old document.
    void set_document_replaced_listener(std::function<void()> listener) { m_document_replaced = std::move(listener); }
    // Fired after each workspace edit has been appended to the change log.
    void set_change_listener(std::function<void(const ChangeEntry&)> listener) { m_change_added = std::move(listener); }

    // Fired when the manufacturing ledger gains an entry or the document is
    // replaced. Any number of shell surfaces may observe it -- the Project
    // pane's print history, the status row's overflow menu -- each holding its
    // own subscription; dropping one never affects another.
    Workspace::WorkspaceSubscription subscribe_ledger(std::function<void()> listener);
    void notify_ledger_changed() const;

    // Both take the document to keep, which already holds the restored model
    // version's regions when that version recorded them.
    void record_managed_restore(const std::string& current_state, const std::string& from_version,
                                const std::string& selected_version);
    void record_chat_restore(const std::string& current_state, const std::string& from_version,
                             const std::string& selected_version, const std::string& conversation_id);
    void notify_chat_restore_published() { notify_document_replaced(); }
    void adopt_managed_state(const std::string& state);

    // The composer draft, kept in the document.
    void        set_draft(const std::string& text) { m_document.set_draft(text); }
    std::string draft() const { return m_document.draft(); }

    // -- Attachment blobs ---------------------------------------------------
    // Blobs live under <JusPrin data dir>/attachments/<id>/<name>. The host
    // owns the semantic record; persistence owns only the bytes on disk.
    std::string attachments_dir() const;
    // Writes bytes to <JusPrin data dir>/relative_path (attachment paths are
    // caller-sanitized). Throws when the write fails.
    void write_attachment_blob(const std::string& relative_path, const std::string& bytes);
    // Reads an attachment blob back, and throws when it cannot; used to rebuild image
    // previews after a reload without persisting them in state.json.
    std::string read_attachment_blob(const std::string& relative_path) const;
    // Removes an attachment's blob directory (relative to the JusPrin data
    // dir); used when a staged attachment is discarded.
    void remove_attachment_dir(const std::string& relative_dir);

    // A clean-sharing copy: the project without conversations or any other
    // auxiliary content.
    Workspace::CommandResult export_clean_copy(const std::string& file_path);

    // The open project's folder in the local project store.
    std::string jusprin_data_dir() const;

private:
    void notify_document_replaced();
    void on_workspace_changed(const Workspace::WorkspaceChanged& change);
    void on_edit(const Workspace::WorkspaceEdit& edit);
    void start_fresh_identity();

    Workspace::IWorkspace&           m_workspace;
    Config                           m_config;
    Workspace::WorkspaceSubscription m_subscription;
    Workspace::WorkspaceSubscription m_edit_subscription;
    ProjectStateDocument             m_document;

    std::function<void()>                   m_document_replaced;
    std::function<void(const ChangeEntry&)> m_change_added;
    struct LedgerObservers;
    std::shared_ptr<LedgerObservers>        m_ledger_observers;

    // Attachment bytes of an in-memory session, by the same relative path a
    // project session writes on disk.
    std::map<std::string, std::string> m_blobs;

    // The session of the project the document belongs to.
    Workspace::ProjectSessionId m_session;
    bool                        m_managed_restore_active{false};
    bool                        m_continuing_project{false};
};

} // namespace Slic3r::GUI::JusPrin::Agent
