#include "SendConnection.hpp"

#include "libslic3r/PresetBundle.hpp"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/GUI_App.hpp"

namespace Slic3r::GUI::JusPrin::Printers {

bool selected_printer_has_connection()
{
    PresetBundle& presets = *wxGetApp().preset_bundle;
    if (!presets.use_bbl_network())
        return !presets.printers.get_edited_preset().config.opt_string("print_host").empty();
    // Nobody signed in and no printer on the network: the send window lists
    // "No available printers" and its Send stays off.
    DeviceManager* devices = wxGetApp().getDeviceManager();
    return devices != nullptr && !devices->get_my_machine_list(devices->get_current_printer_agent_id()).empty();
}

} // namespace Slic3r::GUI::JusPrin::Printers
