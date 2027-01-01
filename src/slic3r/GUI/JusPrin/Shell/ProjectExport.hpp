#pragma once

// Export project 3MF…, for the open project (the Project tab and File menu)
// and for a project on Home.

#include <filesystem>

#include <wx/string.h>

class wxWindow;

namespace Slic3r::GUI::JusPrin {

namespace Workspace {
class ProjectAutosave;
}

// The system's save window, with `file_name` filled in. Empty for Cancel; a
// name typed without .3mf gets it.
std::filesystem::path choose_project_export(wxWindow* parent, const wxString& file_name);

// Writes the open project to `destination`. What the person can fix is told
// here, such as a folder that cannot be written; anything else is thrown.
void export_open_project(Workspace::ProjectAutosave& autosave, const std::filesystem::path& destination);

} // namespace Slic3r::GUI::JusPrin
