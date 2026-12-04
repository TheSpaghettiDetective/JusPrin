#pragma once

namespace Slic3r::GUI::JusPrin {

// Called by BBLPrinterAgent::start_discovery as it starts or stops the search
// in Bambu's network plug-in. Does something on macOS only.
//
// macOS lets an app hear the local network only once the person has allowed
// it (System Settings > Privacy & Security > Local Network), and asks them the
// first time the app tries. It decides this for each socket, and decides again
// only when the app makes a call on that socket. The plug-in opens its search
// socket (UDP 2021) the first time the search starts and keeps it for the life
// of the process: stopping the search and reloading the plug-in both leave it
// open. It then makes no call on it until macOS says a message is waiting. So
// a socket opened before the person clicked Allow was refused, no message was
// ever waiting, and the search stayed silent until the app was restarted.
//
// While the search runs, this makes a call on that socket every two seconds
// that takes nothing from it (nudge_socket), so macOS decides again and the
// search hears printers within seconds of the person allowing it.
//
// Measured on macOS 26.3 with plug-in 02.03.00, 2026-12-03: silent for 24
// seconds after access was allowed, heard the next announcement 0.3 seconds
// after one such call.
void keep_bambu_search_hearing(bool searching);

} // namespace Slic3r::GUI::JusPrin
