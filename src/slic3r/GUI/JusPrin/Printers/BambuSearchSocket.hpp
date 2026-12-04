#pragma once

namespace Slic3r::GUI::JusPrin {

// The UDP port Bambu Lab printers announce themselves on.
constexpr int kBambuSearchPort = 2021;

// The descriptor of this process's UDP socket bound to `port`, or -1 when it
// has none. Bambu's network plug-in opens its search socket inside this
// process and has no API to ask for it. Always -1 on Windows.
int udp_socket_on_port(int port);

// Makes one call on the socket that takes nothing from it and never waits.
// A message that is waiting stays there for the socket's owner to read.
void nudge_socket(int descriptor);

} // namespace Slic3r::GUI::JusPrin
