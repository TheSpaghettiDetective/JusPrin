// What a project produces and shows: an offscreen picture of a plate (the
// thumbnail renderer), its packed attachments, a current slice's or a G-code
// file's layers, text and settings, the files export writes through Orca's own
// writers, and stopping a run the tool system started.

#include "GcodeFile.hpp"
#include "OrcaWorkspaceAdapter.hpp"
#include "ProjectAutosave.hpp"
#include "ProjectVersionStore.hpp"
#include "Workspace.hpp"
#include "slic3r/GUI/JusPrin/OrcaMessages/OwnDialogs.hpp"
#include "slic3r/GUI/JusPrin/Support/Files.hpp"
#include "slic3r/GUI/JusPrin/Support/SaidBy.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Format/STL.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/Thumbnails.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/filesystem.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/nowide/fstream.hpp>
#include <wx/defs.h>
#include <wx/dirdlg.h>
#include <wx/filedlg.h>
#include <wx/gdicmn.h>
#include <wx/image.h>
#include <wx/mstream.h>
#include <wx/thread.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r::GUI::JusPrin::Workspace {
namespace {

namespace fs = boost::filesystem;

constexpr int         kImageEdge   = 1280;
constexpr std::size_t kImageBytes  = 2 * 1024 * 1024;
constexpr std::size_t kTextBytes   = 32 * 1024;
constexpr std::size_t kLayerLimit  = 100;

int plate_index_of(PartPlateList& plates, std::optional<PlateId> plate, ProjectSessionId session)
{
    if (!plate)
        return plates.get_curr_plate_index();
    if (plate->session() != session)
        return -1;
    for (int index = 0; index < plates.get_plate_count(); ++index)
        if (plates.get_plate(index)->id().id == plate->value())
            return index;
    return -1;
}

// The project's settings as OrcaSlicer would slice this plate with them now,
// the steps of Plater::priv::update_background_process and Print::apply: the
// values for the printer's own nozzles, then what it switches off for a print
// like this one, such as the prime tower of a single filament.
DynamicPrintConfig settings_as_sliced(PartPlate& plate)
{
    PresetBundle&      bundle = *wxGetApp().preset_bundle;
    DynamicPrintConfig settings;
    if (bundle.get_printer_extruder_count() > 1) {
        std::vector<int> maps    = plate.get_real_filament_maps(bundle.project_config);
        std::vector<int> volumes = plate.get_filament_volume_maps();
        if (volumes.empty())
            volumes = bundle.get_default_nozzle_volume_types_for_filaments(maps);
        settings = bundle.full_config(true, maps, volumes);
    } else
        settings = bundle.full_config(true);
    // The print host's address and key stay out, as in full_config_secure.
    const DynamicPrintConfig secure = bundle.full_config_secure();
    for (const std::string& key : settings.keys())
        if (!secure.has(key))
            settings.erase(key);
    settings.normalize_fdm_1();
    settings.normalize_fdm_2(int(plate.get_objects_on_this_plate().size()), int(plate.get_extruders(true).size()));
    return settings;
}

std::optional<Camera::ViewAngleType> view_angle(const std::string& view)
{
    static const std::map<std::string, Camera::ViewAngleType> views{
        {"iso", Camera::ViewAngleType::Iso},       {"front", Camera::ViewAngleType::Front},
        {"rear", Camera::ViewAngleType::Rear},     {"left", Camera::ViewAngleType::Left},
        {"right", Camera::ViewAngleType::Right},   {"top", Camera::ViewAngleType::Top},
        {"bottom", Camera::ViewAngleType::Bottom}, {"top_front", Camera::ViewAngleType::Top_Front},
        {"plate", Camera::ViewAngleType::Top_Plate}};
    const auto found = views.find(view);
    return found == views.end() ? std::nullopt : std::optional<Camera::ViewAngleType>(found->second);
}

std::string lower_extension(const fs::path& path) { return boost::algorithm::to_lower_copy(path.extension().string()); }

std::string over_the_limit(std::size_t bytes)
{
    return "The picture is " + std::to_string(bytes) + " bytes, over the limit of " + std::to_string(kImageBytes);
}

// A picture within the caps: as it is when it already fits, otherwise scaled
// to 1280 pixels on its long edge and re-encoded, as JPEG if PNG is still too
// large. Returns why it is not within them, or nothing.
std::string bounded_image(const std::string& bytes, const std::string& extension, AttachmentContent& content)
{
    wxMemoryInputStream input(bytes.data(), bytes.size());
    wxImage             image;
    if (!image.LoadFile(input, wxBITMAP_TYPE_ANY) || !image.IsOk())
        return "The app could not decode that picture";
    const bool encodable = extension == ".png" || extension == ".jpg" || extension == ".jpeg";
    if (encodable && bytes.size() <= kImageBytes && std::max(image.GetWidth(), image.GetHeight()) <= kImageEdge) {
        content.mime_type = extension == ".png" ? "image/png" : "image/jpeg";
        content.data      = bytes;
        content.width     = image.GetWidth();
        content.height    = image.GetHeight();
        return {};
    }
    const double scale = std::min(1.0, double(kImageEdge) / std::max(image.GetWidth(), image.GetHeight()));
    if (scale < 1.0)
        image.Rescale(std::max(1, int(image.GetWidth() * scale)), std::max(1, int(image.GetHeight() * scale)), wxIMAGE_QUALITY_HIGH);
    const auto encode = [&image](wxBitmapType type) {
        wxMemoryOutputStream output;
        if (!image.SaveFile(output, type))
            return std::string();
        std::string encoded(output.GetSize(), '\0');
        output.CopyTo(encoded.data(), encoded.size());
        return encoded;
    };
    std::string encoded = encode(wxBITMAP_TYPE_PNG);
    content.mime_type   = "image/png";
    if (encoded.empty() || encoded.size() > kImageBytes) {
        image.SetOption(wxIMAGE_OPTION_QUALITY, 85);
        encoded           = encode(wxBITMAP_TYPE_JPEG);
        content.mime_type = "image/jpeg";
    }
    if (encoded.empty())
        return "The app opened that picture but could not encode it again to send it";
    if (encoded.size() > kImageBytes)
        return over_the_limit(encoded.size());
    content.data      = std::move(encoded);
    content.width     = image.GetWidth();
    content.height    = image.GetHeight();
    content.truncated = true;
    return {};
}

// Text cut at a character boundary.
std::string bounded_text(std::string text, std::size_t limit, bool& truncated)
{
    if (text.size() <= limit)
        return text;
    truncated = true;
    text.resize(limit);
    while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80)
        text.pop_back();
    if (!text.empty() && (static_cast<unsigned char>(text.back()) & 0x80))
        text.pop_back();
    return text;
}

bool inside(const fs::path& path, const fs::path& root)
{
    if (root.empty())
        return false;
    boost::system::error_code error;
    const fs::path canonical_root = fs::weakly_canonical(root, error);
    const fs::path canonical_path = fs::weakly_canonical(path, error);
    const std::string r = canonical_root.generic_string(), p = canonical_path.generic_string();
    return p.size() >= r.size() && boost::algorithm::to_lower_copy(p.substr(0, r.size())) == boost::algorithm::to_lower_copy(r);
}

} // namespace

CommandResult OrcaWorkspaceAdapter::render_view(const RenderRequest& request, RenderedImage& image)
{
    wxASSERT(wxIsMainThread());
    GLCanvas3D* canvas = m_plater.get_view3D_canvas3D();
    if (canvas == nullptr || !canvas->is_initialized())
        return CommandResult::failure(WorkspaceError::Busy, "The 3D view is not ready to render yet");
    PartPlateList& plates = m_plater.get_partplate_list();
    const int      index  = plate_index_of(plates, request.plate, m_session);
    if (index < 0)
        return CommandResult::failure(WorkspaceError::NotFound, "That plate is not in the open project. Read workspace_inspect for the plate ids.");
    const auto angle = view_angle(request.view);
    if (!angle)
        return CommandResult::failure(WorkspaceError::InvalidArgument, "\"" + request.view + "\" is not a view");
    const unsigned width  = unsigned(std::clamp(request.width, 64, kImageEdge));
    const unsigned height = unsigned(std::clamp(request.height, 64, kImageEdge));
    // The main 3MF thumbnail's parameters: the plate's printable parts, lit.
    ThumbnailData    data;
    ThumbnailsParams params{{}, false, true, false, true, index};
    canvas->render_thumbnail(data, width, height, params, Camera::EType::Ortho, *angle);
    if (!data.is_valid())
        return CommandResult::failure(WorkspaceError::Failed, "The app rendered nothing");
    const auto png = GCodeThumbnails::compress_thumbnail(data, GCodeThumbnailsFormat::PNG);
    if (!png || png->size == 0)
        return CommandResult::failure(WorkspaceError::Failed, "The app rendered the picture but could not encode it");
    if (png->size > kImageBytes)
        return CommandResult::failure(WorkspaceError::Failed, over_the_limit(png->size) + ". Ask for a smaller width and height");
    image.plate  = PlateId(m_session, plates.get_plate(index)->id().id);
    image.view   = request.view;
    image.width  = int(data.width);
    image.height = int(data.height);
    image.png.assign(static_cast<const char*>(png->data), png->size);
    return CommandResult::success();
}

CommandResult OrcaWorkspaceAdapter::read_attachment(const std::string& id, AttachmentContent& content) const
{
    wxASSERT(wxIsMainThread());
    // Only a file the project lists: a relative path inside the attachment
    // folder, outside JusPrin's own state and Orca's thumbnail cache.
    const fs::path root(auxiliary_data_dir());
    const fs::path relative(id);
    const std::string first = relative.empty() ? std::string() : relative.begin()->generic_string();
    bool listed = !id.empty() && !relative.is_absolute() && first != "JusPrin" && first != ".thumbnails";
    for (const auto& part : relative)
        listed = listed && part != ".." && part != ".";
    boost::system::error_code error;
    const fs::path    path  = root / relative;
    const std::string where = " Read workspace_inspect's project section for the project's attachments.";
    if (!listed)
        return CommandResult::failure(WorkspaceError::NotFound, "\"" + id + "\" is not an attachment's id." + where);
    if (const auto reason = why_not_a_file(std::filesystem::u8path(path.string()), "\"" + id + "\""))
        return CommandResult::failure(WorkspaceError::NotFound, *reason + where);
    if (!inside(path, root))
        return CommandResult::failure(WorkspaceError::NotFound, "\"" + id + "\" is outside the project's attachments folder." + where);
    content.id     = relative.generic_string();
    content.folder = first;
    content.bytes  = fs::file_size(path, error);
    const std::string extension = lower_extension(path);
    const std::set<std::string> images{".png", ".jpg", ".jpeg", ".bmp", ".gif", ".webp", ".tif", ".tiff"};
    const std::set<std::string> texts{".txt", ".md", ".csv", ".json", ".xml", ".ini", ".cfg", ".log", ".gcode", ".html", ".htm"};
    if (!images.count(extension) && !texts.count(extension)) {
        content.kind      = "other";
        content.mime_type = extension == ".pdf" ? "application/pdf" : "application/octet-stream";
        return CommandResult::success();
    }
    // Images are read whole (a picture over 64 MB is not an attachment worth
    // decoding); text only as far as the cap.
    if (images.count(extension) && content.bytes > 64 * 1024 * 1024)
        return CommandResult::failure(WorkspaceError::Refused, "That picture is too large to read");
    boost::nowide::ifstream file(path.string(), std::ios::binary);
    std::string bytes;
    if (images.count(extension)) {
        bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        content.kind = "image";
        if (const std::string problem = bounded_image(bytes, extension, content); !problem.empty())
            return CommandResult::failure(WorkspaceError::Failed, problem);
        return CommandResult::success();
    }
    bytes.resize(std::min<std::uint64_t>(content.bytes, kTextBytes + 4));
    file.read(bytes.data(), std::streamsize(bytes.size()));
    bytes.resize(std::size_t(file.gcount()));
    content.kind      = "text";
    content.mime_type = extension == ".json" ? "application/json" : extension == ".md" ? "text/markdown" : "text/plain";
    content.data      = bounded_text(std::move(bytes), kTextBytes, content.truncated);
    content.truncated = content.truncated || content.bytes > kTextBytes;
    return CommandResult::success();
}

SliceInspection OrcaWorkspaceAdapter::inspect_slice(const SliceInspectRequest& request) const
{
    wxASSERT(wxIsMainThread());
    SliceInspection inspection;
    std::string                 source = request.file;
    const GCodeProcessorResult* sliced = nullptr;
    PartPlateList&              plates = m_plater.get_partplate_list();
    PartPlate*                  plate  = plates.get_curr_plate();
    if (source.empty()) {
        const int index = plate_index_of(plates, request.plate, m_session);
        if (index < 0)
            return inspection;
        plate = plates.get_plate(index);
        if (!plate->is_slice_result_valid() || m_plater.is_background_process_slicing() || plate->get_slice_result() == nullptr)
            return inspection;
        sliced = plate->get_slice_result();
        source = !sliced->filename.empty() ? sliced->filename : plate->get_tmp_gcode_path();
    }

    if (request.view == SliceInspectRequest::View::Gcode) {
        read_gcode_lines(source, request.first, inspection);
    } else if (request.view == SliceInspectRequest::View::Settings) {
        compare_gcode_settings(source, settings_as_sliced(*plate), inspection);
    } else {
        std::vector<SliceLayer> layers;
        if (sliced != nullptr) {
            layers = slice_layers(*sliced);
        } else {
            GcodeFileLayers read = gcode_file_layers(source);
            layers            = std::move(read.layers);
            inspection.reason = std::move(read.reason);
        }
        inspection.layer_count  = layers.size();
        const std::size_t count = std::min(request.count, kLayerLimit);
        for (std::size_t index = request.first; index < layers.size() && index < request.first + count; ++index)
            inspection.layers.push_back(std::move(layers[index]));
        if (request.first + count < layers.size())
            inspection.next = request.first + count;
    }
    inspection.valid = inspection.reason.empty();
    return inspection;
}

CommandResult OrcaWorkspaceAdapter::check_export(const ExportRequest& request) const
{
    wxASSERT(wxIsMainThread());
    const std::map<std::string, std::string> wanted{{"gcode", ".gcode"}, {"sliced_3mf", ".3mf"}, {"project_3mf", ".3mf"}, {"stl", ".stl"}};
    const bool folder = request.kind == "presets";
    if (!folder && wanted.count(request.kind) == 0)
        return CommandResult::failure(WorkspaceError::InvalidArgument, "\"" + request.kind + "\" is not an export kind");
    // With no path, the person picks the place next, in the Save window.
    if (!request.path.empty()) {
        const fs::path path = fs::path(request.path);
        boost::system::error_code error;
        if (!path.is_absolute())
            return CommandResult::failure(WorkspaceError::InvalidArgument, "The export path must be absolute");
        const fs::path directory = folder ? path : path.parent_path();
        if (!fs::is_directory(directory, error))
            return CommandResult::failure(WorkspaceError::InvalidArgument, "The path " + directory.generic_string() + " is not a folder" + (error ? ": " + error.message() : std::string()));
        // The app's own folders are not export destinations.
        if (inside(path, fs::path(data_dir())) || inside(path, fs::path(auxiliary_data_dir())))
            return CommandResult::failure(WorkspaceError::InvalidArgument, "The app's own data folders are not an export destination");
        if (!folder) {
            const std::string& expected = wanted.at(request.kind);
            if (lower_extension(path) != expected)
                return CommandResult::failure(WorkspaceError::InvalidArgument, "A " + request.kind + " file ends in " + expected);
            if (fs::exists(path, error) && !request.overwrite)
                return CommandResult::failure(WorkspaceError::InvalidArgument, path.generic_string() + " exists; pass overwrite to replace it");
            if (fs::is_directory(path, error))
                return CommandResult::failure(WorkspaceError::InvalidArgument, path.generic_string() + " is a folder");
        }
    }
    if (request.kind == "gcode" || request.kind == "sliced_3mf") {
        PartPlateList& plates = m_plater.get_partplate_list();
        const int      index  = plate_index_of(plates, request.plate, m_session);
        if (index < 0)
            return CommandResult::failure(WorkspaceError::NotFound, "That plate is not in the open project. Read workspace_inspect for the plate ids.");
        PartPlate* plate = plates.get_plate(index);
        if (!plate->is_slice_result_valid() || plate->get_slice_result() == nullptr || m_plater.is_background_process_slicing())
            return CommandResult::failure(WorkspaceError::NeedsStep, "The plate has no current G-code; it needs a finished slice first");
    }
    if (request.kind == "stl") {
        for (ObjectId id : request.objects)
            if (!resolve(id))
                return id_error(id);
        if (request.objects.empty() && plate_index_of(m_plater.get_partplate_list(), request.plate, m_session) < 0)
            return CommandResult::failure(WorkspaceError::NotFound, "That plate is not in the open project. Read workspace_inspect for the plate ids.");
    }
    if ((request.kind == "sliced_3mf" || request.kind == "project_3mf") &&
        (m_plater.get_view3D_canvas3D() == nullptr || !m_plater.get_view3D_canvas3D()->is_initialized()))
        return CommandResult::failure(WorkspaceError::Busy, "The 3D view is not ready to render the file's thumbnails yet");
    return CommandResult::success();
}

CommandResult OrcaWorkspaceAdapter::export_file(const ExportRequest& request, ExportResult& result)
{
    wxASSERT(wxIsMainThread());
    if (request.path.empty())
        throw std::logic_error("An export was asked to write with no path");
    if (CommandResult checked = check_export(request); !checked.succeeded())
        return checked;
    const fs::path path = fs::path(request.path);
    // The writers below give no reason when the chosen folder refuses them,
    // and that refusal is the person's to fix. Any other failure is ours.
    const std::filesystem::path folder(request.kind == "presets" ? path.native() : path.parent_path().native());
    try {
        const std::string id = ProjectVersionStore::new_id();
        probe_writable(folder / std::filesystem::u8path(".jusprin-probe-" + id));
    } catch (const std::filesystem::filesystem_error& error) {
        if (!system_refused(error, folder))
            throw;
        // In English, as the model reads every tool result; said_by is the
        // person's language.
        return CommandResult::failure(WorkspaceError::Refused, std::string(kSystemName) + " refused writing to " + folder.u8string() + ": " +
                                                                   system_message(error.code()));
    }
    PartPlateList& plates = m_plater.get_partplate_list();
    const int      index  = plate_index_of(plates, request.plate, m_session);
    result = {};
    if (request.kind == "gcode") {
        // The plate's G-code as the slicer wrote it; Orca's export would add
        // only its post-processing scripts and the removable-media handling.
        const GCodeProcessorResult& sliced = *plates.get_plate(index)->get_slice_result();
        const std::string source = !sliced.filename.empty() ? sliced.filename : plates.get_plate(index)->get_tmp_gcode_path();
        std::string error;
        if (copy_file(source, path.string(), error, false) != CopyFileResult::SUCCESS)
            return CommandResult::failure(WorkspaceError::Failed, "The G-code could not be written: " + error);
    } else if (request.kind == "sliced_3mf" || request.kind == "project_3mf") {
        // export_gcode_3mf's strategy for a sliced file; an ordinary save's
        // for a project. Silence keeps the open project's name and path.
        const SaveStrategy strategy = request.kind == "sliced_3mf" ?
                                          SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::WithGcode | SaveStrategy::SkipModel :
                                          SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::ShareMesh;
        if (m_plater.export_3mf(path, strategy, request.kind == "sliced_3mf" ? index : -1) < 0)
            return CommandResult::failure(WorkspaceError::Failed, "The app could not write the file");
    } else if (request.kind == "stl") {
        // The model parts of the chosen objects, or of the plate's objects,
        // as they are placed.
        TriangleMesh mesh;
        std::vector<const ModelObject*> objects;
        for (ObjectId id : request.objects)
            objects.push_back(m_plater.model().objects[resolve(id)->index]);
        if (request.objects.empty())
            for (std::size_t object = 0; object < m_plater.model().objects.size(); ++object)
                if (plates.find_instance_belongs(int(object), 0) == index)
                    objects.push_back(m_plater.model().objects[object]);
        if (objects.empty())
            return CommandResult::failure(WorkspaceError::InvalidArgument, "There is nothing to export on that plate");
        for (const ModelObject* object : objects)
            for (const ModelInstance* instance : object->instances) {
                TriangleMesh part = object->raw_mesh();
                part.transform(instance->get_matrix());
                mesh.merge(part);
            }
        // store_stl returns true whatever happens, and write_binary sees only a
        // file it could not open; a full disk shows in the size.
        boost::system::error_code size_error;
        const std::string not_written = "The STL could not be written to " + path.generic_string();
        if (!mesh.write_binary(path.string().c_str()))
            return CommandResult::failure(WorkspaceError::Failed, not_written + ": the app could not open the file");
        const std::uintmax_t whole = 84 + 50 * std::uintmax_t(mesh.facets_count()), written = fs::file_size(path, size_error);
        if (size_error)
            return CommandResult::failure(WorkspaceError::Failed, not_written + ": " + size_error.message());
        if (written != whole)
            return CommandResult::failure(WorkspaceError::Failed, not_written + " whole: the file holds " + std::to_string(written) + " of " +
                                                                      std::to_string(whole) + " bytes. The disk may be full");
    } else {
        // Orca's export of the presets in use, as edited, system ones
        // included (Orca's menu leaves those out, and in use they usually
        // are system presets with edits); an existing file is replaced only
        // when the call said so.
        result.files = wxGetApp().preset_bundle->export_current_configs(
            path.string(), [&request](const std::string&) { return request.overwrite ? 3 : 2; }, true, true);
        if (result.files.empty())
            return CommandResult::failure(WorkspaceError::InvalidArgument,
                                          "Nothing was written; the preset files exist in that folder (pass overwrite to replace them)");
        boost::system::error_code error;
        // export_current_configs lists a file whether or not it was written.
        for (const std::string& file : result.files) {
            const std::uintmax_t size = fs::file_size(fs::path(file), error);
            if (error || size == 0)
                return CommandResult::failure(WorkspaceError::Failed, "The preset file " + file + " could not be written: " +
                                                                          (error ? error.message() : "it is empty"));
            result.bytes += size;
        }
        return CommandResult::success();
    }
    boost::system::error_code error;
    result.files = {path.string()};
    result.bytes = fs::file_size(path, error);
    if (request.kind == "gcode" || request.kind == "sliced_3mf") {
        // The plate's G-code left the project, as it does through OrcaSlicer's
        // own Export: the same event records it in the print history.
        wxCommandEvent exported(EVT_OUTPUT_EXPORTED);
        exported.SetString(from_path(path));
        exported.SetInt(index);
        m_plater.ProcessWindowEvent(exported);
    }
    return CommandResult::success();
}

std::optional<ExportRequest> OrcaWorkspaceAdapter::choose_export_place(const ExportRequest& request)
{
    wxASSERT(wxIsMainThread());
    AppConfig&     config = *wxGetApp().app_config;
    ExportRequest  chosen = request;
    const auto     app_folder = [this](const std::string& folder) {
        return inside(fs::path(folder), fs::path(data_dir())) || inside(fs::path(folder), fs::path(auxiliary_data_dir()));
    };
    if (request.kind == "presets") {
        // As OrcaSlicer's own export of the presets in use asks for a folder.
        std::string start = config.get_last_dir();
        if (app_folder(start))
            start.clear();
        wxDirDialog dialog(&m_plater, _L("Choose a directory"), from_u8(start), wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST);
        if (OrcaMessages::show_own_modal(dialog) != wxID_OK)
            return std::nullopt;
        chosen.path = into_u8(dialog.GetPath());
        return chosen;
    }

    // check_export refused any other kind before the call waited.
    if (request.kind != "gcode" && request.kind != "sliced_3mf" && request.kind != "stl" && request.kind != "project_3mf")
        throw std::logic_error("\"" + request.kind + "\" is not an export kind");

    // The window, the file type and the name's ending of OrcaSlicer's own
    // exports (Plater::export_gcode, export_gcode_3mf, get_export_file).
    struct Kind { GUI::FileType type; wxString title; std::string ending; std::string checked; };
    const Kind kind = request.kind == "gcode"      ? Kind{FT_GCODE, _L("Save G-code file as:"), ".gcode", ".gcode"} :
                      request.kind == "sliced_3mf" ? Kind{FT_GCODE_3MF, _L("Save Sliced file as:"), ".gcode.3mf", ".3mf"} :
                      request.kind == "stl"        ? Kind{FT_STL, _L("Export STL file:"), ".stl", ".stl"} :
                                                     Kind{FT_3MF, _L("Save file as"), ".3mf", ".3mf"};

    // The name: the object's for one object, else the project's, with the
    // plate as OrcaSlicer names a plate's G-code (Plater::priv::
    // get_export_gcode_filename): its name, or its number when there are
    // several.
    std::string name = into_u8(m_plater.get_project_name());
    PartPlateList& plates = m_plater.get_partplate_list();
    if (request.kind == "stl" && request.objects.size() == 1) {
        if (const auto object = resolve(request.objects.front()))
            name = std::filesystem::u8path(m_plater.model().objects[object->index]->name).stem().u8string();
    } else if (request.kind != "project_3mf") {
        const int index = plate_index_of(plates, request.plate, m_session);
        if (index >= 0) {
            const std::string plate = plates.get_plate(index)->get_plate_name();
            if (!plate.empty())
                name += "_" + plate;
            else if (plates.get_plate_count() > 1)
                name += "_plate_" + std::to_string(index + 1);
        }
    }
    name = sanitize_file_basename(name);
    if (name.empty())
        name = into_u8(_L("Untitled"));

    // The last export's folder, as OrcaSlicer's exports start in; else the
    // project's, never the app's own.
    const fs::path project = into_path(m_plater.get_project_filename(".3mf"));
    std::string    start   = config.get_last_output_dir(project.parent_path().string(), false);
    if (app_folder(start))
        start.clear();

    wxFileDialog dialog(&m_plater, kind.title, from_u8(start), from_u8(name + kind.ending), file_wildcards(kind.type),
                        wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
    if (OrcaMessages::show_own_modal(dialog) != wxID_OK)
        return std::nullopt;
    chosen.path = into_u8(dialog.GetPath());
    // The window asked before replacing the file it returned. A name typed
    // without its ending gets it, as OrcaSlicer's exports add it, and the
    // window never asked about that file.
    chosen.overwrite = true;
    if (lower_extension(into_path(dialog.GetPath())) != kind.checked) {
        chosen.path += kind.checked;
        chosen.overwrite = false;
    }
    config.update_last_output_dir(into_path(dialog.GetPath()).parent_path().string(), false);
    return chosen;
}

CommandResult OrcaWorkspaceAdapter::cancel_slice(bool& stopped)
{
    wxASSERT(wxIsMainThread());
    // The slicing notification's own Cancel: it returns once the run stopped.
    stopped = m_plater.cancel_slicing();
    return CommandResult::success();
}

CommandResult OrcaWorkspaceAdapter::cancel_job(const std::string& handle, bool& stopped)
{
    wxASSERT(wxIsMainThread());
    const auto job = std::find_if(m_jobs.begin(), m_jobs.end(), [&handle](const WorkspaceJob& j) { return j.handle == handle; });
    if (job == m_jobs.end())
        return CommandResult::failure(WorkspaceError::NotFound, "No job has the handle " + handle);
    stopped = job->state == "running";
    // The worker's cancel only asks; the job's own end reports whether it
    // stopped, in the jobs list.
    if (stopped)
        m_plater.get_ui_job_worker().cancel();
    return CommandResult::success();
}

} // namespace Slic3r::GUI::JusPrin::Workspace
