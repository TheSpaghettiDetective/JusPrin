#include "slic3r/GUI/I18N.hpp"

#include "ProjectExport.hpp"

#include "slic3r/GUI/JusPrin/OrcaMessages/OwnDialogs.hpp"
#include "slic3r/GUI/JusPrin/Support/Files.hpp"
#include "slic3r/GUI/JusPrin/Support/SaidBy.hpp"
#include "slic3r/GUI/JusPrin/Workspace/ProjectAutosave.hpp"
#include "slic3r/GUI/JusPrin/Workspace/StoredFormat.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/log/trivial.hpp>

#include <wx/defs.h>
#include <wx/filedlg.h>

#include <filesystem>
#include <string>

namespace Slic3r::GUI::JusPrin {

namespace {

void show_export_error(const wxString& message, const std::string& detail)
{
    BOOST_LOG_TRIVIAL(error) << "Project export failed: " << detail;
    OrcaMessages::show_own_message(nullptr, message, _L("Export failed"));
}

} // namespace

std::filesystem::path choose_project_export(wxWindow* parent, const wxString& file_name)
{
    wxFileDialog dialog(parent, _L("Export project 3MF"), {}, file_name, _L("3MF files") + " (*.3mf)|*.3mf",
                        wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
    if (dialog.ShowModal() != wxID_OK)
        return {};
    std::filesystem::path destination(dialog.GetPath().ToStdWstring());
    if (!boost::iequals(destination.extension().u8string(), ".3mf"))
        destination += ".3mf";
    return destination;
}

void export_open_project(Workspace::ProjectAutosave& autosave, const std::filesystem::path& destination)
{
    // Anything else that fails is ours, and goes up to the handler that
    // reports it.
    try {
        if (!autosave.export_copy(destination))
            show_export_error(_L("The project couldn't be exported. Try again."), autosave.error());
    } catch (const Workspace::SaveRefused& refusal) {
        // The project is saved first; the system refused that save.
        show_export_error(wxString::FromUTF8(said_by(kSystemName, refusal.what())), refusal.what());
    } catch (const std::filesystem::filesystem_error& error) {
        // The chosen folder refused the copy; any other file system error is ours.
        if (!system_refused(error, destination.parent_path()))
            throw;
        show_export_error(wxString::FromUTF8(said_by(kSystemName, error.path1().parent_path().u8string() + ": " +
                                                                      system_message(error.code()))),
                          error.what());
    }
}

} // namespace Slic3r::GUI::JusPrin
