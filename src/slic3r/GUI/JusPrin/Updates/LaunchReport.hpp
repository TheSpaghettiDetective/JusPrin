#pragma once

// Once per run, JusPrin tells its server that it started: its version, what
// the system calls itself, and the install id from LaunchRecord. Nothing
// about the person goes with it, and no token. The server counts installs
// and starts from these reports, so it can see how many downloads become a
// JusPrin that runs. A server that answers with a fault is reported, when
// the person has automatic reports on; one that cannot be reached is not.
//
// Only a run that is an install reports. Two kinds of run are not:
//
// - A run started with --datadir. Test harnesses, scratch copies and
//   developers start the app with a fresh data folder, and every fresh folder
//   makes a fresh install id, so each such run counted on the server as a new
//   install: on 2026-12-03, 37 of the day's 51 first starts were one Mac's
//   test runs.
// - A run the environment points at another server, with JUSPRIN_SERVER_URL
//   or the Agent endpoint override. That is a developer's or a test's run,
//   and its starts are noise on whichever server receives them.
//
// Both are decided here, in the app, so that a test run never sends. A
// server-side filter would have to guess from the report which runs to drop.

namespace Slic3r::GUI::JusPrin::Updates {

// Sends the report on first call; later calls in the same run do nothing.
// Stealth mode, which turns the app's own calls off, turns this off too, as
// do the two kinds of run above (should_report in LaunchRecord.hpp).
void report_launch();

} // namespace Slic3r::GUI::JusPrin::Updates
