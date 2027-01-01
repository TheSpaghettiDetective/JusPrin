#pragma once

#include "libslic3r/Model.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Slic3r::GUI::JusPrin::Workspace {

// The store owns immutable versions of an Orca project. Its caller captures
// on the GUI thread and runs publish() on one worker at a time. A new capture
// is allowed only after that worker has completed and its result is observed.
class ProjectVersionStore
{
public:
    enum class PublishStage { ResourcesDurable, VersionPublished, HeadPublished };
    struct Resource
    {
        std::string id;
        std::string entry;
    };

    struct ObjectResource
    {
        std::uint64_t object_id{0};
        int backup_id{0};
        std::size_t facets{0};
        std::string entry;
        Resource resource;
    };

    struct Version
    {
        std::string id;
        std::uint64_t revision{0};
        // Last raw change included in this immutable model snapshot; zero
        // when the change log was empty.
        std::uint64_t change_seq{0};
        std::string created_at;
        std::string source_path;
        std::vector<ObjectResource> objects;
        std::string project_name;
        // The file the project was opened from, and its MD5 then; empty for
        // a project started empty.
        std::string opened_from;
        std::string opened_digest;
        // The region annotations of this model (the project document's
        // "regions" when it was saved): they label modifiers, paint and
        // overrides in the model, so they are versioned with it.
        nlohmann::json regions = nlohmann::json::array();
    };

    struct Capture
    {
        Version version;
        std::filesystem::path pending_dir;
        std::shared_ptr<Model> frozen;
        std::vector<std::uint64_t> changed_objects;
        std::map<std::uint64_t, std::string> signatures;
    };

    struct Materialization
    {
        std::filesystem::path directory;
        std::filesystem::path metadata;
        std::filesystem::path absent_original;
        std::string semantic_state;
        nlohmann::json regions; // the version's own
        bool empty{false};
    };

    // What a list shows of a saved project.
    struct Summary
    {
        Version     version;  // the latest
        std::string document; // the project document as last published
    };
    // Reads it while the project stays closed: nothing is locked, recovered,
    // flushed or written, so the project can be opened or saved meanwhile, by
    // this window or another. Any thread. Nothing for a project that never
    // held a model; throws for one that could not be opened.
    static std::optional<Summary> read_summary(const std::filesystem::path& project);
    // A project has a card once it has held a model, whatever it holds now: a
    // person who deleted every object can still go back to an earlier version.
    static bool held_model(const std::filesystem::path& project);

    ProjectVersionStore(std::filesystem::path root, std::string project_id);
    ~ProjectVersionStore();
    ProjectVersionStore(const ProjectVersionStore&) = delete;
    ProjectVersionStore& operator=(const ProjectVersionStore&) = delete;

    const std::string& project_id() const { return m_project_id; }
    const std::string& head_id() const { return m_head_id; }
    std::filesystem::path pending_metadata_path(const std::string& version_id);

    // export_3mf(Backup | Silence) must have completed at metadata_path before
    // freeze() is called. freeze() preserves Orca backup IDs in its copy.
    Capture freeze(Model& live, const std::string& version_id, std::uint64_t revision,
                   std::string semantic_state, std::string source_path, std::string created_at);
    bool unchanged(const Capture& capture) const;
    void discard(const Capture& capture) const;
    void publish(Capture capture);
    // The current project document advances independently of model history.
    // Publishing it before a model version keeps both durable across a crash.
    void publish_document(std::string semantic_state);
    void ensure_durable_head();
    void set_publish_stage_hook(std::function<void(PublishStage)> hook) { m_publish_stage_hook = std::move(hook); }
    void seed_from_live(Model& live);
    Materialization materialize(const std::string& version_id) const;
    void remove_materialization(const Materialization& materialization) const;
    // Committed manifests change only in their name (rename), and this store is their only writer,
    // so the list is read when the project opens and then kept in memory. The
    // Agent page builds its restore points from it, so a folder that stops
    // being readable cannot break the page; saves into it still fail.
    std::vector<Version> history() const;
    // The project document as last published; empty before the first one.
    const std::string& current_document() const { return m_last_semantic_state; }
    // The name lives in the latest version's manifest, and the versions after
    // it take it over. Only a project that holds a version has a name here.
    void rename(const std::string& project_name);
    // Starts another project, `project_id`, from this one's latest version:
    // its model, and with `document` its chats and the files they name. The
    // earlier versions and the kept G-code stay behind. `document` is this
    // project's own with the new identity. All of it or nothing is left.
    void copy_latest_to(const std::string& project_id, const std::string& project_name, const std::string& document,
                        const std::string& created_at) const;
    // Deletes the project's folder, its card first: HEAD goes before the rest,
    // so a file the system keeps leaves no project behind that opens broken.
    // The store is closed afterwards and must not be used again.
    void delete_project();
    void pin(const std::string& version_id);
    // A chat restore spans Orca model publication and the independent
    // document write. An interrupted marker blocks reopening rather than
    // exposing a chat against a possibly mismatched model.
    void begin_chat_restore(const std::string& from_version, const std::string& to_version,
                            const std::string& conversation_id);
    void finish_chat_restore();
    void prune(std::size_t max_versions, std::uintmax_t max_bytes,
               const std::set<std::string>& live_attachments = {});

    static std::string new_id();
    static void validate_export_archive(const std::filesystem::path& archive);
    static void publish_export_archive(const std::filesystem::path& temporary,
                                       const std::filesystem::path& destination);

private:
    std::filesystem::path version_dir(const std::string& id) const;
    std::filesystem::path resource_path(const std::string& id) const;
    Version read_version(const std::string& id) const;
    void load_head();
    void write_head(const std::string& current, const std::vector<std::string>& versions);
    void recover_uncommitted();
    void create_and_lock();
    void create_on_first_write();
    bool locked() const;
    void lock();
    void unlock();

    std::filesystem::path m_root;
    std::string m_project_id;
    std::string m_head_id;
    std::vector<std::string> m_committed_ids;
    std::vector<Version> m_history; // the committed ids that have a manifest, in order
    std::map<std::uint64_t, ObjectResource> m_last_resources;
    std::map<std::uint64_t, std::string> m_last_signatures;
    std::shared_ptr<Model> m_last_model;
    std::string m_last_metadata_digest;
    nlohmann::json m_last_regions;
    std::string m_last_semantic_state;
    bool m_document_durable{false};
    bool m_head_needs_sync{false};
    std::function<void(PublishStage)> m_publish_stage_hook;
#ifdef _WIN32
    void* m_lock_handle{nullptr};
#else
    int m_lock_fd{-1};
#endif
};

} // namespace Slic3r::GUI::JusPrin::Workspace
