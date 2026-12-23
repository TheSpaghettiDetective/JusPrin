#include "slic3r/GUI/I18N.hpp"

#include "ProjectAutosave.hpp"

#include "slic3r/GUI/JusPrin/Agent/ProjectPersistence.hpp"
#include "slic3r/GUI/JusPrin/Support/Base64.hpp"
#include "slic3r/GUI/JusPrin/Support/ErrorReport.hpp"
#include "slic3r/GUI/JusPrin/Support/Files.hpp"
#include "slic3r/GUI/JusPrin/Support/OutsideText.hpp"
#include "slic3r/GUI/JusPrin/Support/SaidBy.hpp"
#include "StoredFormat.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/GCode/Thumbnails.hpp"
#include "libslic3r/miniz_extension.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace Slic3r::GUI::JusPrin::Workspace {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kProbeInterval = std::chrono::seconds(2);
constexpr auto kEditQuietPeriod = std::chrono::milliseconds(1500);
constexpr auto kSemanticMaxDelay = std::chrono::seconds(15);
constexpr std::size_t kMaxVersions = 200;
constexpr std::uintmax_t kMaxBytes = std::uintmax_t{4} * 1024 * 1024 * 1024;
constexpr std::size_t kMaxPreviewBytes = 2 * 1024 * 1024;

std::filesystem::path preview_path(const std::filesystem::path& project)
{
    return project / "preview.json";
}

std::string saved_preview(const std::filesystem::path& project, const std::string& version)
{
    std::ifstream file(preview_path(project), std::ios::binary);
    if (!file) return {};
    const auto saved = nlohmann::json::parse(file, nullptr, false);
    if (!saved.is_object() || !saved.contains("version") || !saved["version"].is_string() ||
        !saved.contains("url") || !saved["url"].is_string() || saved["version"] != version)
        return {};
    const std::string url = saved["url"].get<std::string>();
    return url.size() <= (kMaxPreviewBytes * 4 / 3 + 64) &&
           url.rfind("data:image/png;base64,", 0) == 0 ? url : std::string();
}

void write_preview(const std::filesystem::path& project, const std::string& version, const std::string& url)
{
    const auto temporary = project / ("preview-" + ProjectVersionStore::new_id() + ".tmp");
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file << nlohmann::json{{"version", version}, {"url", url}}.dump();
        file.flush();
        if (!file) throw std::runtime_error("Could not write local project preview");
    }
    std::error_code error;
#ifdef _WIN32
    std::filesystem::remove(preview_path(project), error);
    error.clear();
#endif
    std::filesystem::rename(temporary, preview_path(project), error);
    if (error) {
        std::filesystem::remove(temporary);
        throw std::runtime_error("Could not publish local project preview: " + system_message(error));
    }
}

std::string source_preview(const std::string& source)
{
    const auto path = std::filesystem::u8path(source);
    std::error_code error;
    if (path.extension() != ".3mf" || !std::filesystem::is_regular_file(path, error))
        return {};
    const std::string png = bbs_3mf_get_thumbnail(source.c_str());
    if (png.size() < 8 || png.size() > kMaxPreviewBytes ||
        png.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) != 0)
        return {};
    return "data:image/png;base64," + base64_encode(png);
}

boost::filesystem::path boost_path(const std::filesystem::path& path)
{
#ifdef _WIN32
    return boost::filesystem::path(path.wstring());
#else
    return boost::filesystem::path(path.string());
#endif
}

std::vector<size_t> load_managed_checkpoint(Plater& plater,
                                            const ProjectVersionStore::Materialization& materialized,
                                            LoadStrategy strategy)
{
    // A Restore load skips Orca's 3MF preset safety check (Plater.cpp): the
    // checkpoint is this app's own copy of a project already checked when it
    // was first opened.
    //
    // Orca does not reload a project preset with no parent preset. It rebuilds
    // it from the project's settings and names it after the file, which for a
    // checkpoint is ".3mf", so every reload added "(.3mf)" to the name the
    // person saw. Keep the saved names while the checkpoint loads.
    struct KeepPresetNames
    {
        std::vector<PresetCollection*> collections;
        explicit KeepPresetNames(PresetBundle& bundle) : collections{&bundle.prints, &bundle.filaments, &bundle.printers}
        {
            for (PresetCollection* presets : collections)
                presets->keep_external_preset_names = true;
        }
        ~KeepPresetNames()
        {
            for (PresetCollection* presets : collections)
                presets->keep_external_preset_names = false;
        }
    } keep_names(*wxGetApp().preset_bundle);
    return plater.load_files(
        std::vector<boost::filesystem::path>{boost_path(materialized.metadata),
                                             boost_path(materialized.absent_original)},
        strategy, false);
}

bool project_edit(WorkspaceChangeReasons reasons)
{
    return has_reason(reasons, WorkspaceChangeReasons::Project) ||
           has_reason(reasons, WorkspaceChangeReasons::Contents) ||
           has_reason(reasons, WorkspaceChangeReasons::Transform) ||
           has_reason(reasons, WorkspaceChangeReasons::Plates) ||
           has_reason(reasons, WorkspaceChangeReasons::Settings) ||
           has_reason(reasons, WorkspaceChangeReasons::History);
}

// The folders in the projects folder, or nothing when that folder exists but
// cannot be listed (its permissions, a storage fault): callers say so rather
// than treat it as holding no projects. No projects folder yet is a new
// installation with none.
std::vector<std::filesystem::path> project_folders(const std::filesystem::path& root, std::error_code& error)
{
    std::vector<std::filesystem::path> folders;
    // exists() clears the error for a path that is not there; is_directory()
    // reports it as an error.
    if (!std::filesystem::exists(root, error) && !error)
        return folders;
    std::filesystem::directory_iterator it(root, error);
    for (const std::filesystem::directory_iterator end; !error && it != end; it.increment(error))
        folders.push_back(it->path());
    return folders;
}

// A project has a card once it has held a model, whatever it holds now: a
// person who deleted every object can still go back to an earlier version.
bool authored_head(const std::filesystem::path& project)
{
    std::ifstream head(project / "HEAD", std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(head)), std::istreambuf_iterator<char>());
    if (content.empty()) return false;
    const auto versions = nlohmann::json::parse(content).at("versions").get<std::vector<std::string>>();
    return std::any_of(versions.rbegin(), versions.rend(), [&project](const std::string& id) {
        std::ifstream manifest(project / "versions" / std::filesystem::u8path(id) / "manifest.json", std::ios::binary);
        return manifest && !nlohmann::json::parse(manifest).at("objects").empty();
    });
}

// The MD5 of a file's content; empty when it cannot be read.
std::string file_digest(const std::filesystem::path& path)
{
    try {
        std::string name = path.u8string(), digest;
        return std::filesystem::is_regular_file(path) && bbl_calc_md5(name, digest) ? digest : std::string();
    } catch (const std::exception&) {
        return {};
    }
}

bool same_source_path(const std::filesystem::path& first, const std::filesystem::path& second)
{
    if (first.empty() || second.empty()) return false;
    std::error_code error;
    if (std::filesystem::exists(first, error) && !error &&
        std::filesystem::exists(second, error) && !error &&
        std::filesystem::equivalent(first, second, error) && !error)
        return true;
    error.clear();
    const auto normalized_first = std::filesystem::weakly_canonical(first, error);
    if (error) return false;
    error.clear();
    const auto normalized_second = std::filesystem::weakly_canonical(second, error);
    if (error) return false;
#ifdef _WIN32
    std::wstring left = normalized_first.wstring(), right = normalized_second.wstring();
    std::transform(left.begin(), left.end(), left.begin(), [](wchar_t value) { return std::towlower(value); });
    std::transform(right.begin(), right.end(), right.begin(), [](wchar_t value) { return std::towlower(value); });
    return left == right;
#else
    return normalized_first == normalized_second;
#endif
}

void append_text(std::ostringstream& out, const std::string& value)
{
    out << value.size() << ':' << value;
}

void append_config(std::ostringstream& out, const DynamicPrintConfig& config)
{
    auto keys = config.keys();
    std::sort(keys.begin(), keys.end());
    out << keys.size() << ';';
    for (const std::string& key : keys) {
        append_text(out, key);
        append_text(out, config.opt_serialize(key));
    }
}

void append_transform(std::ostringstream& out, const Transform3d& transform)
{
    for (int index = 0; index < 16; ++index)
        out << transform.matrix().data()[index] << ',';
}

// Managed checkpoints keep their captured settings; ordinary 3MF exports keep Orca's
// actual preset-difference list. Rewrite only the unpublished backup archive.
void protect_saved_settings(const std::filesystem::path& metadata)
{
    constexpr const char* entry = "Metadata/project_settings.config";
    mz_zip_archive source, target;
    mz_zip_zero_struct(&source);
    mz_zip_zero_struct(&target);
    if (!open_zip_reader(&source, metadata.u8string()))
        throw std::runtime_error("Could not read captured project metadata");

    bool target_open = false;
    auto rewritten = metadata;
    rewritten += ".rewrite";
    try {
        const int entry_index = mz_zip_reader_locate_file(&source, entry, nullptr, 0);
        if (entry_index < 0)
            throw std::runtime_error("Captured project settings are missing");
        size_t size = 0;
        void* data = mz_zip_reader_extract_file_to_heap(&source, entry, &size, 0);
        if (!data)
            throw std::runtime_error("Could not read captured project settings");
        std::string original(static_cast<const char*>(data), size);
        mz_free(data);

        auto settings = nlohmann::json::parse(original);
        const auto& colours = settings.at("filament_colour");
        if (!colours.is_array() || colours.empty())
            throw std::runtime_error("Captured project has no filament settings");
        std::vector<std::string> keys;
        for (auto it = settings.begin(); it != settings.end(); ++it)
            if (it.key() != "version" && it.key() != "name" && it.key() != "from" &&
                it.key() != "different_settings_to_system")
                keys.push_back(it.key());
        const std::string protected_keys = escape_strings_cstyle(keys);
        settings["different_settings_to_system"] =
            std::vector<std::string>(colours.size() + 2, protected_keys);
        const std::string replacement = settings.dump(1, '\t') + '\n';

        if (!open_zip_writer(&target, rewritten.u8string()))
            throw std::runtime_error("Could not rewrite captured project metadata");
        target_open = true;
        for (mz_uint index = 0; index < mz_zip_reader_get_num_files(&source); ++index) {
            const bool added = int(index) == entry_index ?
                mz_zip_writer_add_mem(&target, entry, replacement.data(), replacement.size(), MZ_DEFAULT_COMPRESSION) :
                mz_zip_writer_add_from_zip_reader(&target, &source, index);
            if (!added)
                throw std::runtime_error("Could not copy captured project metadata entry");
        }
        if (!mz_zip_writer_finalize_archive(&target))
            throw std::runtime_error("Could not finalize captured project metadata");
        target_open = false;
        if (!close_zip_writer(&target))
            throw std::runtime_error("Could not close rewritten project metadata");
        if (!close_zip_reader(&source))
            throw std::runtime_error("Could not close captured project metadata");
#ifdef _WIN32
        // This archive is still unpublished staging data; Windows cannot rename over it.
        std::filesystem::remove(metadata);
#endif
        std::filesystem::rename(rewritten, metadata);
    } catch (...) {
        if (target_open) close_zip_writer(&target);
        if (source.m_zip_mode == MZ_ZIP_MODE_READING) close_zip_reader(&source);
        std::error_code ignored;
        std::filesystem::remove(rewritten, ignored);
        throw;
    }
}

} // namespace

ProjectAutosave::ProjectAutosave(Plater& plater, Agent::ProjectPersistence& persistence, IWorkspace& workspace,
                                 std::filesystem::path root)
    : m_plater(plater), m_persistence(persistence), m_workspace(workspace), m_root(std::move(root)),
      m_next_probe(Clock::now()), m_last_edit(Clock::now()), m_last_semantic_edit(Clock::now())
{
    m_subscription = m_workspace.subscribe([this](const WorkspaceChanged& change) {
        if (!project_edit(change.reasons))
            return;
        ++m_event_sequence;
        m_last_edit = Clock::now();
        m_state = State::Saving;
    });
    adopt_project();
}

ProjectAutosave::~ProjectAutosave()
{
    m_subscription.reset();
    if (m_worker.valid())
        m_worker.wait();
}

std::string ProjectAutosave::project_name() const
{
    return m_project_name.empty() ? std::string(m_plater.get_project_name().ToUTF8()) : m_project_name;
}

void ProjectAutosave::fail(const std::string& message)
{
    // An exception's own words, which name files in the code page on Windows.
    m_error = outside_text(message);
    BOOST_LOG_TRIVIAL(error) << "Local project save failed: " << m_error;
    m_error_refused = false;
    m_state = State::Failed;
}

void probe_writable(const std::filesystem::path& probe)
{
    std::filesystem::create_directory(probe);
    std::filesystem::remove(probe);
}

void ProjectAutosave::refused(const std::filesystem::filesystem_error& error)
{
    if (!system_refused(error, m_root)) {
        fail(error.what());
        throw;
    }
    throw_refused(error.what(), m_root.u8string() + ": " + system_message(error.code()));
}

void ProjectAutosave::throw_refused(const std::string& reason, const std::string& refusal)
{
    fail(reason);
    m_error = refusal;
    m_error_refused = true;
    throw SaveRefused(refusal);
}

void ProjectAutosave::observe_document_change()
{
    const auto revision = m_persistence.document().doc_revision();
    if (revision == m_seen_semantic_revision)
        return;
    const auto now = Clock::now();
    m_seen_semantic_revision = revision;
    m_last_semantic_edit = now;
    if (!m_first_semantic_edit)
        m_first_semantic_edit = now;
    m_state = State::Saving;
}

std::string ProjectAutosave::observed_input() const
{
    // Only native printable project state belongs in checkpoint detection.
    // Conversation, plans, intent, audit, and print facts are durable in the
    // current document and cannot force a model export.
    // The scan touches identities, timestamps and small metadata, never mesh
    // triangles or Orca's 3MF writer.
    std::ostringstream out;
    out << std::setprecision(17) << m_event_sequence << ';';
    append_text(out, m_persistence.document().project_id());
    append_text(out, m_plater.get_project_name().ToUTF8().data());
    append_text(out, m_plater.get_project_filename(".3mf").ToUTF8().data());
    const Model& model = m_plater.model();
    out << model.id().id << ';' << model.objects.size() << ';';
    // The record's contents, not whether it exists: OrcaSlicer's project
    // info panel makes an empty one whenever it refreshes, which holds
    // nothing new to save.
    const ModelInfo no_info;
    const ModelInfo& info = model.model_info ? *model.model_info : no_info;
    append_text(out, info.cover_file);
    append_text(out, info.description);
    append_text(out, info.model_name);
    for (const auto& [plate_index, codes] : model.plates_custom_gcodes) {
        out << plate_index << ',' << int(codes.mode) << ',' << codes.gcodes.size() << ';';
        for (const auto& code : codes.gcodes) {
            out << code.print_z << ',' << int(code.type) << ',' << code.extruder << ';';
            append_text(out, code.color);
            append_text(out, code.extra);
        }
    }
    for (const ModelObject* object : model.objects) {
        out << object->id().id << ',' << object->printable << ',' << object->auto_drop << ','
            << static_cast<const ModelConfig&>(object->config).timestamp()
            << ',' << object->layer_height_profile.timestamp() << ';';
        append_text(out, object->name);
        out << object->brim_points.size() << ';';
        for (const auto& point : object->brim_points)
            out << point.pos.x() << ',' << point.pos.y() << ',' << point.pos.z() << ',' << point.head_front_radius << ';';
        out << object->volumes.size() << ';';
        for (const ModelVolume* volume : object->volumes) {
            out << volume->id().id << ',' << volume->mesh_ptr().get() << ',' << int(volume->type())
                << ',' << static_cast<const ModelConfig&>(volume->config).timestamp()
                << ',' << volume->supported_facets.timestamp()
                << ',' << volume->seam_facets.timestamp() << ',' << volume->mmu_segmentation_facets.timestamp()
                << ',' << volume->fuzzy_skin_facets.timestamp() << ';';
            append_text(out, volume->name);
            append_text(out, volume->material_id());
            append_transform(out, volume->get_matrix());
        }
        out << object->instances.size() << ';';
        for (const ModelInstance* instance : object->instances) {
            out << instance->id().id << ',' << instance->printable
                << ',' << instance->arrange_order << ';';
            append_transform(out, instance->get_matrix());
        }
    }
    PartPlateList& plates = m_plater.get_partplate_list();
    out << plates.get_plate_count() << ';';
    for (int index = 0; index < plates.get_plate_count(); ++index) {
        PartPlate* plate = plates.get_plate(index);
        out << plate->id().id << ',' << int(plate->get_bed_type()) << ',' << plate->is_locked()
            << ',' << int(plate->get_filament_map_mode()) << ';';
        append_text(out, plate->get_plate_name());
        for (int filament : plate->get_filament_maps()) out << filament << ',';
        out << ';';
        append_config(out, *plate->config());
    }
    if (const PresetBundle* presets = wxGetApp().preset_bundle)
        append_config(out, presets->full_config_secure());
    return out.str();
}

void ProjectAutosave::trim_history()
{
    try {
        std::set<std::string> live_attachments;
        for (const auto& attachment : m_persistence.document().attachments())
            if (!attachment.stored_name.empty())
                live_attachments.insert(attachment.relative_path());
        m_store->prune(kMaxVersions, kMaxBytes, live_attachments);
        m_warning.clear();
    } catch (const std::exception& error) {
        // The current head was already committed. A retention failure leaves
        // extra old data and must not misreport the current project as unsaved.
        m_warning = std::string("Local history cleanup failed: ") + error.what();
        BOOST_LOG_TRIVIAL(warning) << m_warning;
    }
}

bool ProjectAutosave::settle(bool wait)
{
    if (!m_worker.valid())
        return true;
    if (!wait && m_worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return false;
    try {
        m_worker.get();
        if (m_worker_kind == WorkerKind::Model) {
            m_committed_head = m_store->head_id();
            m_last_capture_input = std::move(m_inflight_capture_input);
            m_seen_model_input = m_last_capture_input;
            trim_history();
        }
        if (m_worker_kind == WorkerKind::Document)
            m_committed_semantic_revision = m_inflight_semantic_revision;
        m_worker_kind = WorkerKind::None;
        if (m_seen_semantic_revision == m_committed_semantic_revision)
            m_first_semantic_edit.reset();
        m_error.clear();
        // A main-thread edit may have landed while the worker wrote the
        // frozen revision. Probe again before saying the current model is saved.
        m_state = State::Saving;
        m_next_probe = Clock::now();
        return true;
    } catch (const std::filesystem::filesystem_error& error) {
        m_worker_kind = WorkerKind::None;
        m_inflight_capture_input.clear();
        refused(error);
    } catch (const std::exception& error) {
        m_worker_kind = WorkerKind::None;
        m_inflight_capture_input.clear();
        fail(error.what());
        throw;
    } catch (...) {
        m_worker_kind = WorkerKind::None;
        m_inflight_capture_input.clear();
        fail("project version writer failed");
        throw;
    }
}

void ProjectAutosave::settle_before_reading()
{
    try {
        settle(true);
    } catch (const SaveRefused&) {
    }
}

void ProjectAutosave::adopt_project()
{
    const std::string id = m_persistence.document().project_id();
    if (m_store && m_store->project_id() == id)
        return;
    settle_before_reading();
    discard_if_never_saved();
    m_store.reset();
    if (id.empty())
        throw std::runtime_error("open project has no identity");
    m_store = std::make_unique<ProjectVersionStore>(m_root, id);
    m_last_capture_input.clear();
    m_seen_model_input.clear();
    m_inflight_capture_input.clear();
    m_committed_head = m_store->head_id();
    m_committed_semantic_revision = m_committed_head.empty() ? 0 : m_persistence.document().doc_revision();
    m_seen_semantic_revision = m_persistence.document().doc_revision();
    m_last_semantic_edit = Clock::now();
    m_first_semantic_edit = m_seen_semantic_revision != m_committed_semantic_revision ?
        std::optional<Clock::time_point>(m_last_semantic_edit) : std::nullopt;
    const auto versions = m_store->history();
    m_project_name = versions.empty() ? std::string() : versions.back().project_name;
    m_opened_from = versions.empty() ? std::string() : versions.back().opened_from;
    m_opened_digest = versions.empty() ? std::string() : versions.back().opened_digest;
    if (const std::string file = m_plater.get_project_filename(".3mf").ToUTF8().data(); versions.empty() && !file.empty()) {
        m_opened_from = file;
        m_opened_digest = file_digest(std::filesystem::u8path(file));
    }
    m_revision = 0;
    for (const auto& version : versions)
        m_revision = std::max(m_revision, version.revision);
    m_state = State::Saving;
    m_next_probe = Clock::now();
}

bool ProjectAutosave::capture(bool wait_for_commit)
{
    if (!m_store)
        return false;
    std::filesystem::path metadata;
    try {
        const std::string id = ProjectVersionStore::new_id();
        metadata = m_store->pending_metadata_path(id);
        ++m_capture_attempts;
        const int result = m_plater.export_3mf(boost_path(metadata),
                                                SaveStrategy::Backup | SaveStrategy::Silence);
        if (result < 0)
            throw std::runtime_error("The app could not capture project metadata");
        protect_saved_settings(metadata);
        const wxString source = m_plater.get_project_filename(".3mf");
        auto frozen = m_store->freeze(m_plater.model(), id, ++m_revision, m_persistence.document().dump(),
                                      source.ToUTF8().data(), m_persistence.timestamp());
        const auto& changes = m_persistence.document().changes();
        if (!changes.empty())
            frozen.version.change_seq = changes.back().seq;
        const auto semantic_revision = m_persistence.document().doc_revision();
        m_committed_semantic_revision = semantic_revision;
        if (m_seen_semantic_revision == semantic_revision)
            m_first_semantic_edit.reset();
        const std::string plater_name(m_plater.get_project_name().ToUTF8());
        const std::string untitled(_L("Untitled").ToUTF8());
        frozen.version.project_name = m_project_name.empty() ? plater_name : m_project_name;
        // A project with no name yet takes its first object's. One the store
        // already named keeps it: a reopened project's Orca name reads
        // Untitled, and its next version must not rename it.
        if ((m_project_name.empty() || m_project_name == untitled) && (plater_name.empty() || plater_name == untitled) &&
            !m_plater.model().objects.empty())
            frozen.version.project_name = std::filesystem::u8path(m_plater.model().objects.front()->name).stem().u8string();
        m_project_name = frozen.version.project_name;
        // A project adopted before Orca named its file gets it with its first
        // version.
        if (m_opened_from.empty() && m_store->head_id().empty() && !source.empty()) {
            m_opened_from   = source.ToUTF8().data();
            m_opened_digest = file_digest(std::filesystem::u8path(m_opened_from));
        }
        frozen.version.opened_from = m_opened_from;
        frozen.version.opened_digest = m_opened_digest;
        if (m_store->unchanged(frozen)) {
            m_store->discard(frozen);
            m_last_capture_input = observed_input();
            m_seen_model_input = m_last_capture_input;
            m_seen_semantic_revision = semantic_revision;
            m_first_semantic_edit.reset();
            m_error.clear();
            m_state = State::Saved;
            return true;
        }
        m_state = State::Saving;
        if (wait_for_commit) {
            m_store->publish(std::move(frozen));
            m_committed_head = m_store->head_id();
            m_last_capture_input = observed_input();
            m_seen_model_input = m_last_capture_input;
            m_seen_semantic_revision = semantic_revision;
            m_first_semantic_edit.reset();
            trim_history();
            m_error.clear();
            m_state = State::Saved;
        } else {
            m_inflight_capture_input = observed_input();
            m_seen_model_input = m_inflight_capture_input;
            m_inflight_semantic_revision = semantic_revision;
            m_worker_kind = WorkerKind::Model;
            m_worker = std::async(std::launch::async, [this, frozen = std::move(frozen)]() mutable {
                m_store->publish(std::move(frozen));
            });
        }
        return true;
    } catch (const std::exception& error) {
        m_worker_kind = WorkerKind::None;
        if (!metadata.empty())
            std::filesystem::remove_all(metadata.parent_path());
        if (const auto* refusal = dynamic_cast<const std::filesystem::filesystem_error*>(&error))
            refused(*refusal);
        fail(error.what());
        throw;
    }
}

bool ProjectAutosave::persist_document(bool wait_for_commit)
{
    if (!m_store)
        return false;
    try {
        const std::string state = m_persistence.document().dump();
        const auto revision = m_persistence.document().doc_revision();
        m_state = State::Saving;
        if (wait_for_commit) {
            m_store->publish_document(state);
            m_committed_semantic_revision = revision;
            m_seen_semantic_revision = revision;
            m_first_semantic_edit.reset();
            m_error.clear();
            m_state = State::Saved;
        } else {
            m_inflight_semantic_revision = revision;
            m_worker_kind = WorkerKind::Document;
            m_worker = std::async(std::launch::async, [this, state] {
                m_store->publish_document(state);
            });
        }
        return true;
    } catch (const std::filesystem::filesystem_error& error) {
        m_worker_kind = WorkerKind::None;
        refused(error);
    } catch (const std::exception& error) {
        m_worker_kind = WorkerKind::None;
        fail(error.what());
        throw;
    }
}

void ProjectAutosave::tick()
{
    // A failure of ours is reported when saving goes from working to failing.
    // The retries after it are recorded and logged, not reported again, until
    // a save succeeds. The state cannot tell: a retry sets it to Saving while
    // it runs; the error stays until a save succeeds. A refusal throws
    // SaveRefused every time, for the caller to tell once.
    const bool failing = m_state != State::Saved && !m_error.empty() && !m_error_refused;
    // A file still opening is saved once it has opened (save_now says why).
    if (m_plater.is_loading_project())
        return;
    try {
        adopt_project();
        if (!settle(false) && m_worker.valid())
            return;
        observe_document_change();
        const auto now = Clock::now();
        if (now < m_next_probe)
            return;
        m_next_probe = now + kProbeInterval;
        if (blank()) {
            m_error.clear();
            m_state = State::Saved;
            return;
        }
        const std::string model_input = observed_input();
        if (model_input != m_seen_model_input) {
            m_seen_model_input = model_input;
            m_last_edit = now;
            m_state = State::Saving;
        }
        const bool document_pending = m_persistence.document().doc_revision() != m_committed_semantic_revision;
        const bool document_due = document_pending &&
            (now - m_last_semantic_edit >= kEditQuietPeriod ||
             (m_first_semantic_edit && now - *m_first_semantic_edit >= kSemanticMaxDelay));
        // A continuously edited model must not starve the current document.
        // Model capture also publishes the document, so a ready model still
        // takes precedence until the document's maximum delay is reached.
        if (document_due && m_first_semantic_edit && now - *m_first_semantic_edit >= kSemanticMaxDelay) {
            persist_document(false);
            return;
        }
        const bool model_pending = m_store->head_id().empty() || model_input != m_last_capture_input;
        const bool held          = model_pending && m_capture_hold && m_capture_hold();
        if (model_pending && !held) {
            // A save draws nothing (save_now says why), so it does not wait for the 3D view.
            GLCanvas3D* canvas = m_plater.get_view3D_canvas3D();
            if ((canvas != nullptr && canvas->get_gizmos_manager().is_in_editing_mode(true)) ||
                now - m_last_edit < kEditQuietPeriod)
                return;
            capture(false);
        } else if (document_pending) {
            if (!document_due)
                return;
            persist_document(false);
        } else if (!held) {
            // Nothing is left to save, so an earlier failure no longer holds.
            m_error.clear();
            m_state = State::Saved;
            m_first_semantic_edit.reset();
        }
    } catch (const SaveRefused&) {
        throw;
    } catch (const std::exception& error) {
        const auto* refusal = dynamic_cast<const std::filesystem::filesystem_error*>(&error);
        if (refusal != nullptr && system_refused(*refusal, m_root))
            refused(*refusal);
        fail(error.what());
        if (!failing)
            throw;
    }
}

std::optional<std::vector<ProjectAutosave::ManagedProject>> ProjectAutosave::projects(std::optional<std::filesystem::filesystem_error>* unreadable)
{
    settle_before_reading();
    // Home can be opened before the first project switch. Render the current
    // project once here; the preview is independent of the frequent backups.
    ensure_current_preview();
    std::error_code listing;
    const std::vector<std::filesystem::path> folders = project_folders(m_root, listing);
    if (listing) {
        BOOST_LOG_TRIVIAL(error) << "Local projects could not be listed: " << m_root.u8string() << ": " << system_message(listing);
        if (unreadable != nullptr)
            unreadable->emplace("The local projects folder could not be read", m_root, listing);
        return std::nullopt;
    }
    std::vector<ManagedProject> result;
    for (const auto& folder : folders) {
        try {
            // Inside the try: a project folder that cannot be read is skipped
            // like any other unavailable project, not the whole list.
            if (!std::filesystem::is_directory(folder) || !std::filesystem::exists(folder / "HEAD"))
                continue;
            if (!authored_head(folder))
                continue;
            const std::string id = folder.filename().u8string();
            const auto add = [&result, &folder, &id](const ProjectVersionStore::Version& version,
                                                     const Agent::ProjectStateDocument& document, bool readable) {
                const auto source = std::filesystem::u8path(version.source_path);
                const std::string name = !version.project_name.empty() ? version.project_name : source.stem().u8string();
                ManagedProject project{id, name, version.created_at, version.source_path, folder.u8string()};
                if (readable)
                    project.gcodes = document.gcode_records();
                try {
                    project.thumbnail_url = saved_preview(folder, version.id);
                    if (project.thumbnail_url.empty()) {
                        // A project whose latest version was never rendered
                        // here has no preview sidecar for it. Orca's original
                        // 3MF thumbnail keeps its Home card useful until the
                        // project is next opened and rendered locally.
                        project.thumbnail_url = source_preview(version.source_path);
                        if (!project.thumbnail_url.empty())
                            write_preview(folder, version.id, project.thumbnail_url);
                    }
                } catch (const std::exception& error) {
                    // A damaged preview must not hide an otherwise healthy
                    // local project from Home.
                    BOOST_LOG_TRIVIAL(warning) << "Local project preview unavailable: " << error.what();
                }
                result.push_back(std::move(project));
            };
            // The open project's document is the one in memory, which can be
            // ahead of the file by the last few seconds of edits.
            if (m_store && id == m_store->project_id()) {
                const auto versions = m_store->history();
                if (!versions.empty())
                    add(versions.back(), m_persistence.document(), true);
            } else {
                ProjectVersionStore other(m_root, id);
                const auto versions = other.history();
                Agent::ProjectStateDocument document;
                const bool readable = document.load(other.current_document()) == Agent::ProjectStateDocument::LoadResult::Loaded;
                if (!versions.empty())
                    add(versions.back(), document, readable);
            }
        } catch (const ChatRestoreInterrupted&) {
            // Nothing recovers such a project yet, so it stays off Home.
            report_unexpected_error("listing the saved projects", describe_current_exception());
        } catch (const std::exception& error) {
            BOOST_LOG_TRIVIAL(warning) << "Managed project unavailable: " << folder.u8string() << ": " << error.what();
        }
    }
    std::sort(result.begin(), result.end(), [](const ManagedProject& a, const ManagedProject& b) {
        return a.updated_at > b.updated_at;
    });
    return result;
}

bool ProjectAutosave::has_local_project_for_source(const std::filesystem::path& source) const
{
    return !projects_for_source(source).empty();
}

std::vector<ProjectAutosave::SourceMatch> ProjectAutosave::projects_for_source(const std::filesystem::path& source) const
{
    if (source.empty())
        return std::vector<SourceMatch>{};
    std::optional<std::string> digest_now; // read once, when a match needs it
    const auto changed = [&](const std::string& digest) -> std::optional<bool> {
        if (digest.empty())
            return std::nullopt;
        if (!digest_now)
            digest_now = file_digest(source);
        if (digest_now->empty())
            return std::nullopt;
        return *digest_now != digest;
    };
    std::vector<std::pair<std::filesystem::file_time_type, SourceMatch>> matches;
    std::error_code error;
    const std::vector<std::filesystem::path> folders = project_folders(m_root, error);
    if (error)
        throw ProjectsUnreadable("The local projects folder " + m_root.u8string() + " could not be read: " + system_message(error));
    for (const auto& folder : folders) {
        try {
            // A project folder that cannot be read is skipped, as in projects().
            if (!std::filesystem::is_directory(folder) || !std::filesystem::is_regular_file(folder / "HEAD"))
                continue;
            std::ifstream head_file(folder / "HEAD", std::ios::binary);
            const std::string head((std::istreambuf_iterator<char>(head_file)), std::istreambuf_iterator<char>());
            if (head.empty()) continue;
            std::vector<std::string> versions;
            if (head.front() == '{')
                versions = nlohmann::json::parse(head).at("versions").get<std::vector<std::string>>();
            else {
                std::string version = head;
                if (!version.empty() && version.back() == '\n') version.pop_back();
                versions.push_back(std::move(version));
            }
            for (auto it = versions.rbegin(); it != versions.rend(); ++it) {
                if (it->empty() || it->find_first_of("/\\") != std::string::npos) continue;
                std::ifstream manifest_file(folder / "versions" / std::filesystem::u8path(*it) / "manifest.json", std::ios::binary);
                if (!manifest_file) continue;
                const nlohmann::json manifest = nlohmann::json::parse(manifest_file);
                if (same_source_path(source, std::filesystem::u8path(manifest.value("sourcePath", std::string()))) ||
                    same_source_path(source, std::filesystem::u8path(manifest.value("openedFrom", std::string())))) {
                    auto updated = std::filesystem::last_write_time(folder / "HEAD");
                    if (std::filesystem::is_regular_file(folder / "current-state.json"))
                        updated = std::max(updated, std::filesystem::last_write_time(folder / "current-state.json"));
                    matches.emplace_back(updated, SourceMatch{folder.filename().u8string(), manifest.value("projectName", std::string()),
                                                              false, changed(manifest.value("openedDigest", std::string()))});
                    break;
                }
            }
        } catch (const std::exception& error) {
            BOOST_LOG_TRIVIAL(warning) << "Local project source index unavailable: " << folder.u8string()
                                       << ": " << error.what();
        }
    }
    std::sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first > b.first : a.second.id > b.second.id;
    });
    std::vector<SourceMatch> result;
    result.reserve(matches.size());
    for (const auto& [updated, match] : matches)
        result.push_back(match);
    const wxString     current_source = m_plater.get_project_filename(".3mf");
    const std::string& current_id     = m_persistence.document().project_id();
    const bool         ours           = m_store && m_store->project_id() == current_id;
    if (same_source_path(source, std::filesystem::u8path(current_source.ToUTF8().data())) ||
        (ours && same_source_path(source, std::filesystem::u8path(m_opened_from)))) {
        auto current = std::find_if(result.begin(), result.end(), [&](const SourceMatch& match) { return match.id == current_id; });
        if (current != result.end())
            std::rotate(result.begin(), current, current + 1);
        else if (!current_id.empty())
            result.insert(result.begin(), SourceMatch{current_id, project_name()});
        result.front().current = true;
        if (ours)
            result.front().changed = changed(m_opened_digest);
    }
    return result;
}

void ProjectAutosave::record_opened_from(const std::filesystem::path& source)
{
    adopt_project();
    if (!m_opened_from.empty())
        return;
    m_opened_from   = source.u8string();
    m_opened_digest = file_digest(source);
}

bool ProjectAutosave::open_managed_project(const std::string& project_id)
{
    // A second open inside this one would lock the project folder a second
    // time and be refused as open in another window, and before that it
    // would save the project this one is halfway through replacing.
    if (m_opening) {
        BOOST_LOG_TRIVIAL(info) << "Open of local project " << project_id << " skipped: another open is still loading";
        return false;
    }
    m_opening = true;
    const ScopeGuard opened([this] { m_opening = false; });
    m_open_refused_newer     = false;
    m_open_refused_elsewhere = false;
    m_open_refusal.clear();
    // The open saves the current project first; the system may refuse that.
    try {
        if (!save_now())
            return false;
    } catch (const SaveRefused& refusal) {
        m_open_refusal = refusal.what();
        return false;
    }
    ensure_current_preview();
    if (m_store->project_id() == project_id)
        return true;
    const std::string previous_id = m_store->head_id();
    std::optional<ProjectVersionStore::Materialization> target_materialized;
    std::unique_ptr<ProjectVersionStore> target;
    bool replacement_started = false;
    const auto load = [this](const ProjectVersionStore::Materialization& materialized,
                             const ProjectVersionStore::Version& version) {
        m_plater.reset();
        m_plater.take_snapshot("Open local project", UndoRedo::SnapshotType::ProjectSeparator);
        auto strategy = LoadStrategy::Restore;
        if (materialized.empty)
            strategy = strategy | LoadStrategy::AllowEmpty;
        const auto loaded = load_managed_checkpoint(m_plater, materialized, strategy);
        if ((loaded.empty() && !materialized.empty) || (materialized.empty && !m_plater.model().objects.empty()))
            throw std::runtime_error("local project could not be restored");
        m_plater.set_project_filename(wxString::FromUTF8(version.source_path));
    };
    try {
        target = std::make_unique<ProjectVersionStore>(m_root, project_id);
        const auto versions = target->history();
        if (versions.empty() || versions.back().id != target->head_id())
            throw std::runtime_error("local project has no current version");
        target_materialized = target->materialize(target->head_id());
        replacement_started = true;
        load(*target_materialized, versions.back());
        m_persistence.adopt_managed_state(target_materialized->semantic_state);
        target->seed_from_live(m_plater.model());
        m_last_capture_input = observed_input();
        m_seen_model_input = m_last_capture_input;
        m_committed_semantic_revision = m_persistence.document().doc_revision();
        m_seen_semantic_revision = m_committed_semantic_revision;
        m_first_semantic_edit.reset();
        if (m_active_materialization && m_active_materialization_project == m_store->project_id()) {
            try {
                m_store->remove_materialization(*m_active_materialization);
            } catch (const std::exception& cleanup_error) {
                m_warning = std::string("Old project workspace could not be removed: ") + cleanup_error.what();
                BOOST_LOG_TRIVIAL(warning) << m_warning;
            }
        }
        discard_if_never_saved();
        m_store = std::move(target);
        m_project_name = versions.back().project_name;
        m_opened_from = versions.back().opened_from;
        m_opened_digest = versions.back().opened_digest;
        m_active_materialization = *target_materialized;
        m_active_materialization_project = project_id;
        m_committed_head = m_store->head_id();
        m_revision = 0;
        for (const auto& version : versions)
            m_revision = std::max(m_revision, version.revision);
        m_error.clear();
        m_state = State::Saved;
        m_next_probe = Clock::now() + kProbeInterval;
        return true;
    } catch (const std::exception& error) {
        const std::string reason = error.what();
        m_open_refused_newer     = dynamic_cast<const NewerFormatError*>(&error) != nullptr;
        m_open_refused_elsewhere = dynamic_cast<const ProjectOpenElsewhere*>(&error) != nullptr;
        if (const auto* refusal = dynamic_cast<const std::filesystem::filesystem_error*>(&error);
            refusal != nullptr && system_refused(*refusal, m_root))
            m_open_refusal = m_root.u8string() + ": " + system_message(refusal->code());
        if (replacement_started) {
            try {
                const auto previous = m_store->materialize(previous_id);
                const auto versions = m_store->history();
                const auto old = std::find_if(versions.begin(), versions.end(), [&previous_id](const auto& version) {
                    return version.id == previous_id;
                });
                if (old == versions.end())
                    throw std::runtime_error("previous project version was not found");
                load(previous, *old);
                m_persistence.adopt_managed_state(previous.semantic_state);
                m_store->seed_from_live(m_plater.model());
                m_active_materialization = previous;
                m_active_materialization_project = m_store->project_id();
                if (target && target_materialized)
                    target->remove_materialization(*target_materialized);
            } catch (const std::exception& rollback_error) {
                fail(reason + "; previous project also failed to reload: " + rollback_error.what());
                throw std::runtime_error(m_error);
            }
        }
        fail(reason);
        // Anything else, such as a damaged project, is ours.
        if (!m_open_refused_newer && !m_open_refused_elsewhere && m_open_refusal.empty())
            throw;
        return false;
    }
}

wxString ProjectAutosave::open_failure() const
{
    if (m_open_refused_newer)
        return _L("This project was saved by a newer version of JusPrin. Get the new version to open it.");
    if (m_open_refused_elsewhere)
        return _L("This project is open in another JusPrin window. Close it there, then try again.");
    if (!m_open_refusal.empty())
        return wxString::FromUTF8(said_by(kSystemName, m_open_refusal));
    return _L("The project couldn't be opened. Try again.");
}

void ProjectAutosave::ensure_current_preview()
{
    if (!m_store || m_store->head_id().empty() || m_plater.model().objects.empty())
        return;
    try {
        const auto project = m_root / std::filesystem::u8path(m_store->project_id());
        if (!saved_preview(project, m_store->head_id()).empty())
            return;
        GLCanvas3D* canvas = m_plater.get_view3D_canvas3D();
        if (canvas == nullptr || !canvas->is_initialized() || m_plater.get_partplate_list().get_plate_count() == 0)
            return;
        ThumbnailData data;
        // Frame all model volumes, including objects on other plates.
        ThumbnailsParams params{{}, false, true, false, true, 0, false};
        canvas->render_thumbnail(data, 256, 256, params, Camera::EType::Ortho);
        if (!data.is_valid())
            return;
        const bool has_subject = [&data] {
            for (std::size_t pixel = 3; pixel < data.pixels.size(); pixel += 4)
                if (data.pixels[pixel] != 0)
                    return true;
            return false;
        }();
        if (!has_subject)
            return;
        const auto png = GCodeThumbnails::compress_thumbnail(data, GCodeThumbnailsFormat::PNG);
        if (!png || !png->data || png->size == 0 || png->size > kMaxPreviewBytes)
            return;
        write_preview(project, m_store->head_id(),
                      "data:image/png;base64," + base64_encode(std::string(static_cast<const char*>(png->data), png->size)));
    } catch (const std::exception& error) {
        // A preview is derived display data. A failed render or cache write
        // must not prevent opening the committed project.
        BOOST_LOG_TRIVIAL(warning) << "Local project preview unavailable: " << error.what();
    }
}

bool ProjectAutosave::blank() const
{
    return m_plater.model().objects.empty() && m_store->head_id().empty();
}

void ProjectAutosave::discard_if_never_saved()
{
    settle_before_reading();
    if (!m_store || !m_store->head_id().empty())
        return;
    // Attachments and a chat's pictures go to the project's folder as they
    // come, and leave with the project when nothing was ever saved. Another
    // instance with this project identity may have saved here since. A folder
    // that can't be removed has no HEAD, so it has no card and does no harm.
    const auto folder = m_root / std::filesystem::u8path(m_store->project_id());
    std::error_code ignored;
    if (!std::filesystem::exists(folder / "HEAD", ignored))
        std::filesystem::remove_all(folder, ignored);
}

bool ProjectAutosave::save_now()
{
    // While OrcaSlicer opens a file its model is half loaded, and the chat
    // still belongs to the project being left until OrcaSlicer's notice
    // says it was replaced. A reply that ends or a tool call can ask for a
    // save then, because the open's progress dialog lets events through.
    // Nothing is written: the project being left was saved in full before
    // OrcaSlicer released it, and the opened file is saved once it has opened.
    if (m_plater.is_loading_project())
        return true;
    try {
        adopt_project();
        settle_before_reading(); // A failed older write can be retried from the live model.
        m_store->ensure_durable_head();
        observe_document_change();
        if (blank()) {
            m_error.clear();
            m_state = State::Saved;
            return true;
        }
        if (!m_store->head_id().empty() && !m_last_capture_input.empty() &&
            observed_input() == m_last_capture_input) {
            if (m_persistence.document().doc_revision() != m_committed_semantic_revision)
                return persist_document(true);
            m_error.clear();
            m_state = State::Saved;
            return true;
        }
        // A save does not need the 3D view: export_3mf's backup draws no plate
        // pictures, and Home's picture is drawn separately when the view can
        // (ensure_current_preview). On a computer where OpenGL could not be
        // activated the view never starts, and OrcaSlicer still saves there,
        // without pictures. Refusing left every change of the person's or
        // the AI's unsaved (JUSPRIN-APP-C, 2026-12-03).
        GLCanvas3D* canvas = m_plater.get_view3D_canvas3D();
        if (canvas != nullptr && canvas->get_gizmos_manager().is_in_editing_mode(true)) {
            fail("Finish the current tool edit before replacing the project");
            return false;
        }
        return capture(true);
    } catch (const SaveRefused&) {
        throw;
    } catch (const std::filesystem::filesystem_error& error) {
        refused(error);
    } catch (const std::exception& error) {
        fail(error.what());
        throw;
    }
}

std::string ProjectAutosave::current_version() const
{
    return m_committed_head;
}

std::vector<ProjectVersionStore::Version> ProjectAutosave::history()
{
    if (m_worker.valid())
        settle_before_reading();
    return m_store ? m_store->history() : std::vector<ProjectVersionStore::Version>{};
}

std::optional<std::string> ProjectAutosave::pin_current()
{
    if (!save_now())
        return std::nullopt;
    const std::string id = m_store->head_id();
    if (id.empty())
        return id;
    try {
        m_store->pin(id);
    } catch (const std::filesystem::filesystem_error& error) {
        // Pinning writes into the project folder like any save, so a folder
        // that cannot be written is a failed save, shown and retried.
        refused(error);
    } catch (const std::exception& error) {
        fail(error.what());
        throw;
    }
    return id;
}

bool ProjectAutosave::restore(const std::string& version_id)
{
    return restore_impl(version_id, {});
}

bool ProjectAutosave::restore_chat(const std::string& version_id, const std::string& conversation_id)
{
    return restore_impl(version_id, conversation_id);
}

bool ProjectAutosave::restore_impl(const std::string& version_id, const std::string& conversation_id)
{
    const bool chat = !conversation_id.empty();
    std::string before_id;
    std::string before_state;
    std::optional<ProjectVersionStore::Materialization> materialized;
    bool replacement_started = false;
    bool marker_written = false;
    try {
        if (!save_now())
            return false;
        if (version_id == m_committed_head && !chat)
            return true;
        before_id = m_committed_head;
        before_state = m_persistence.document().dump();
        m_store->pin(before_id);
        m_store->pin(version_id);
        if (chat) {
            m_store->begin_chat_restore(before_id, version_id, conversation_id);
            marker_written = true;
        }
        if (version_id == before_id) {
            // Resuming on the committed model version moves no model. The
            // document transition still has to be durable before input
            // moves to the resumed chat.
            m_persistence.record_chat_restore(before_state, before_id, version_id, conversation_id);
            if (!persist_document(true))
                throw std::runtime_error(m_error);
            m_store->finish_chat_restore();
            m_persistence.notify_chat_restore_published();
            return true;
        }
        materialized = m_store->materialize(version_id);
        const auto selected = m_store->history();
        const auto version = std::find_if(selected.begin(), selected.end(), [&version_id](const auto& item) {
            return item.id == version_id;
        });
        if (version == selected.end())
            throw std::runtime_error("selected project version is unavailable");
        m_persistence.during_managed_restore([&] {
            replacement_started = true;
            m_plater.reset();
            m_plater.take_snapshot("Restore project version", UndoRedo::SnapshotType::ProjectSeparator);
            auto strategy = LoadStrategy::Restore;
            if (materialized->empty)
                strategy = strategy | LoadStrategy::AllowEmpty;
            const auto loaded = load_managed_checkpoint(m_plater, *materialized, strategy);
            if (loaded.empty() && !materialized->empty)
                throw std::runtime_error("The app could not restore the selected model");
            if (materialized->empty && !m_plater.model().objects.empty())
                throw std::runtime_error("the empty project version restored geometry unexpectedly");
            m_plater.set_project_filename(wxString::FromUTF8(version->source_path));
            m_persistence.adopt_managed_state(before_state);
            // The regions come back with the model they label.
            m_persistence.document().restore_regions(materialized->regions);
            const std::string kept_state = m_persistence.document().dump();
            m_last_edit = Clock::now();
            if (!capture(true))
                throw std::runtime_error(m_error);
            if (chat)
                m_persistence.record_chat_restore(kept_state, before_id, version_id, conversation_id);
            else
                m_persistence.record_managed_restore(kept_state, before_id, version_id);
            if (!persist_document(true))
                throw std::runtime_error(m_error);
        });
        if (m_active_materialization && m_active_materialization_project == m_store->project_id()) {
            try {
                m_store->remove_materialization(*m_active_materialization);
            } catch (const std::exception& cleanup_error) {
                m_warning = std::string("Old restore workspace could not be removed: ") + cleanup_error.what();
                BOOST_LOG_TRIVIAL(warning) << m_warning;
            }
        }
        m_active_materialization = *materialized;
        m_active_materialization_project = m_store->project_id();
        if (chat) {
            m_store->finish_chat_restore();
            m_persistence.notify_chat_restore_published();
        }
        return true;
    } catch (const std::exception& error) {
        const std::string reason = error.what();
        // The system refused a write of the restore itself, or a save inside
        // it: the person's, as any save's.
        const auto* system  = dynamic_cast<const std::filesystem::filesystem_error*>(&error);
        const std::string refusal = dynamic_cast<const SaveRefused*>(&error) != nullptr ? reason :
                                    system != nullptr && system_refused(*system, m_root) ?
                                        m_root.u8string() + ": " + system_message(system->code()) : std::string();
        if (marker_written && !replacement_started &&
            m_persistence.document().active_conversation_id() != conversation_id) {
            try {
                m_store->finish_chat_restore();
            } catch (const std::exception& cleanup_error) {
                fail(reason + "; restoration marker cleanup failed: " + cleanup_error.what());
                return false;
            }
        }
        if (replacement_started && m_store && m_store->head_id() == before_id) {
            try {
                const auto previous = m_store->materialize(before_id);
                const auto versions = m_store->history();
                const auto old = std::find_if(versions.begin(), versions.end(), [&before_id](const auto& item) {
                    return item.id == before_id;
                });
                if (old == versions.end())
                    throw std::runtime_error("previous project version is unavailable");
                m_plater.reset();
                m_plater.take_snapshot("Recover previous project version", UndoRedo::SnapshotType::ProjectSeparator);
                auto strategy = LoadStrategy::Restore;
                if (previous.empty)
                    strategy = strategy | LoadStrategy::AllowEmpty;
                const auto loaded = load_managed_checkpoint(m_plater, previous, strategy);
                if ((loaded.empty() && !previous.empty) || (previous.empty && !m_plater.model().objects.empty()))
                    throw std::runtime_error("previous project version could not be reloaded");
                m_plater.set_project_filename(wxString::FromUTF8(old->source_path));
                m_persistence.adopt_managed_state(before_state);
                m_store->seed_from_live(m_plater.model());
                m_active_materialization = previous;
                m_active_materialization_project = m_store->project_id();
                if (materialized)
                    m_store->remove_materialization(*materialized);
                if (marker_written)
                    m_store->finish_chat_restore();
            } catch (const std::exception& rollback_error) {
                fail(reason + "; previous project also failed to reload: " + rollback_error.what());
                return false;
            }
        }
        if (!refusal.empty())
            throw_refused(reason, refusal);
        fail(reason);
        return false;
    }
}

bool ProjectAutosave::export_copy(const std::filesystem::path& destination)
{
    if (!save_now())
        return false;
    if (destination.empty() || !boost::iequals(destination.extension().u8string(), ".3mf"))
        throw std::runtime_error("choose a .3mf export destination");
    const std::string id = ProjectVersionStore::new_id();
    const auto temporary = destination.parent_path() /
        std::filesystem::path(L".jusprin-pending-" + std::wstring(id.begin(), id.end()) + L".3mf");
    // The 3MF writer gives no reason when the folder refuses it.
    probe_writable(temporary);
    try {
        const auto exported = m_workspace.export_project_archive(temporary.u8string());
        if (!exported.succeeded())
            throw std::runtime_error(exported.message);
        ProjectVersionStore::publish_export_archive(temporary, destination);
        return true;
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw;
    }
}

} // namespace Slic3r::GUI::JusPrin::Workspace
