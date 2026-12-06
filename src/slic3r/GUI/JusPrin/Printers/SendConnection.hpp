#pragma once

// Whether the selected printer has something a sliced plate can be sent to:
// for a printer on Bambu's network, a printer Bambu's send window lists
// (SelectMachineDialog reads the same list); for any other printer, a print
// host. The chat's model is told this with every message, and the AI's send
// (print_dialog_open) is refused without it. The Print button does not ask.
//
// GUI thread only.

namespace Slic3r::GUI::JusPrin::Printers {

bool selected_printer_has_connection();

} // namespace Slic3r::GUI::JusPrin::Printers
