#pragma once

// What a Klipper printer reports through its Moonraker host -- what it is
// doing, its job, its camera, and what its multi-filament unit holds -- and
// how fresh that reading is. No wx and no Orca types: the parsing and the
// freshness rules are testable without a GUI or a printer. HostLaneReader
// does the network half and hands readings in here.
//
// The two sources and what they mean mirror OrcaSlicer's own
// MoonrakerPrinterAgent (fetch_moonraker_filament_data and
// fetch_hh_filament_info). That agent cannot be called for this: its readers
// are private, run on the calling thread, and write the shared device state;
// and its status stream is compiled out, so the device it feeds never counts
// as live. When upstream changes what those two functions accept, change the
// parsers here to match.

#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r::GUI::JusPrin::Printers {

// One lane that holds filament. `colour` is "#RRGGBB", or empty when the lane
// reported none or one that is not a colour: a missing colour is not white.
struct HostLane
{
    int         index{0}; // the lane's tool number, from 0
    std::string material; // as the unit names it, such as "PLA"
    std::string colour;
};

// A reply read as one of the two sources. `unit` is false when the source
// shows no multi-filament unit; `loaded` then is empty.
struct UnitReport
{
    bool                  unit{false};
    std::vector<HostLane> loaded; // in lane order
};

// "#RRGGBB" for "#RRGGBB", "RRGGBB", "0xRRGGBB" or "RRGGBBAA"; empty otherwise.
std::string lane_colour(const std::string& raw);

// The body of GET /server/database/item?namespace=lane_data (AFC, and Happy
// Hare since February 2026). A unit is there when any entry has a lane
// number; a lane holds filament when it names a material. Nothing when the
// body is not that reply.
std::optional<UnitReport> parse_lane_data(const std::string& body);

// The body of GET /printer/objects/query?mmu (Happy Hare). A unit is there
// when `mmu` names a positive gate count; a gate holds filament when its
// status is above zero and it names a material. Nothing when the body is not
// that reply.
std::optional<UnitReport> parse_happy_hare(const std::string& body);

// What Klipper says it is doing, from one GET /printer/objects/query of
// webhooks, print_stats and display_status. Each string is Klipper's own
// value, as the Status Reference names them.
struct KlipperState
{
    std::string           klippy;         // webhooks.state: ready, startup, shutdown, error
    std::string           klippy_message; // the first line of webhooks.state_message
    std::string           print;          // print_stats.state: standby, printing, paused, complete, cancelled, error
    std::string           filename;       // print_stats.filename, as uploaded
    std::string           message;        // print_stats.message: why a print stopped or paused
    double                print_duration{0.}; // seconds spent printing, pauses left out
    std::optional<double> progress;           // display_status.progress, 0 to 1
    // Degrees Celsius now. Only a Flashforge's reading gives them.
    std::optional<double> nozzle_temperature;
    std::optional<double> bed_temperature;
};

// The body of that query; nothing when the body is not its reply.
std::optional<KlipperState> parse_klipper_state(const std::string& body);

// The newest job in Moonraker's print history, from GET
// /server/history/list?limit=1&order=desc. Its record outlives the job, so it
// says how the last print ended after Klipper has gone back to standby.
struct HostJob
{
    std::string filename;
    // completed, cancelled, error, klippy_shutdown, klippy_disconnect,
    // interrupted, or in_progress while it runs.
    std::string status;
    double      estimated_time{0.}; // the slicer's estimate, seconds; 0 when it gave none
    double      end_time{0.};       // seconds since the epoch; 0 while it runs
};

// Nothing when the body is not that reply, or the history is empty.
std::optional<HostJob> parse_last_job(const std::string& body);

// A camera the host lists, with its addresses made absolute against the
// host's own: Moonraker hands out paths such as "/webcam/?action=stream".
struct HostCamera
{
    std::string stream_url;   // an MJPEG stream an <img> can show; empty for any other kind of stream
    std::string snapshot_url; // one JPEG; empty when the camera has none
};

// The first enabled camera in GET /server/webcams/list that the card can
// show, against `host_url`, "http://host:port". Nothing when there is none.
std::optional<HostCamera> parse_webcams(const std::string& body, const std::string& host_url);

// What a Moonraker printer is doing, as a card says it.
enum class HostActivity
{
    Ready,        // Klipper ready, nothing running
    Printing,
    Paused,
    Starting,     // Klipper still starting up
    KlipperDown,  // Moonraker answers and Klipper does not: shut down, in error, or not running
};

HostActivity host_activity(const KlipperState& state);

// What one attempt to read a host found.
struct HostReading
{
    // The host answered: as Moonraker does, for a Moonraker host; at its local
    // API, for a Flashforge; with any HTTP reply at its page, for any other.
    bool reached{false};
    // What is loaded, when the host said: empty for a unit with nothing loaded
    // and for a printer with no unit alike -- both are the printer saying
    // there is nothing to show. Absent when the host did not say.
    std::optional<std::vector<HostLane>> loaded;
    // A Moonraker host's: what Klipper said, when it did; absent with
    // Klipper not running, which Moonraker answers 503.
    std::optional<KlipperState> klipper;
    std::optional<HostJob>      last_job;
    std::optional<HostCamera>   camera;
    // What came back instead, for the log, when it did not answer.
    std::string failure;
    // Moonraker answered, refusing the app's key (401 or 403), or a Flashforge
    // refusing its serial number or access code.
    bool key_refused{false};
};

// The body of a Flashforge's reply to POST :8898/detail, its local API. What
// the printer is doing is put in Klipper's words, which the card, the menu and
// the printer list already read. A status that is none of ready, printing or
// paused -- busy, heating, calibrating, in error -- leaves `klipper` absent:
// the printer is there, and no claim is made about what it is doing.
HostReading parse_flashforge_detail(const std::string& body);

enum class HostLink { Checking, Reachable, Unreachable };

struct HostStatus
{
    HostLink                             link{HostLink::Checking};
    // While Unreachable: the last attempt was the host refusing the key.
    bool                                 key_refused{false};
    // Only while Reachable, and only when the host said.
    std::optional<std::vector<HostLane>> loaded;
    std::optional<KlipperState>          klipper;
    std::optional<HostJob>               last_job;
    std::optional<HostCamera>            camera;
    // When the printer was last connected, by the wall clock, for "Last
    // connected": the host answered and, behind Moonraker, Klipper was up. A
    // Pi answering for a shut-down Klipper does not count. Kept in memory
    // only, so absent after a restart until the printer is connected again.
    std::optional<std::chrono::system_clock::time_point> last_connected;
};

// What a printer behind a print host is doing, from the host's latest
// reading, as the app's list of printers gives it to the AI: Unknown while
// nothing has been read lately, while Klipper is starting, and for a host
// that answers without saying what its printer is doing. A refused key and a
// stopped Klipper are kept apart from Offline, as the printer's card on Home
// keeps them: each is fixed somewhere else than the printer's power or
// network, and calling them offline sends the person to the wrong place.
enum class ListedActivity { Unknown, Offline, KeyRefused, KlipperStopped, Idle, Printing, Paused };

ListedActivity listed_activity(const HostStatus& status);

// A reading counts for as long as a Bambu printer's pushed data does
// (PrinterSetup::has_recent_printer_data): three missed polls.
inline constexpr std::chrono::seconds kHostReadingFresh{30};
inline constexpr std::chrono::seconds kHostPollInterval{10};

// The latest reading of each host, keyed by whatever identifies the host's
// settings: a changed address or key is a different host. Thread-safe: the
// readings arrive on worker threads.
class HostReadings
{
public:
    using Clock = std::chrono::steady_clock;
    using Wall  = std::chrono::system_clock;

    // Reachable while an answer is fresh; Unreachable while the last attempt,
    // itself fresh, failed with no fresh answer; Checking otherwise -- never
    // asked, or asked too long ago to say.
    HostStatus status(const std::string& key, Clock::time_point now) const;

    // True, and the attempt recorded as started, when `key` is due another
    // read: none in flight and none started in the last poll interval.
    bool begin(const std::string& key, Clock::time_point now);
    void finish(const std::string& key, HostReading reading, Clock::time_point now, Wall::time_point wall = Wall::now());

    // The host answered some other request, such as a connection test. It
    // says nothing about what is loaded, nor whether Klipper is up.
    void note_answered(const std::string& key, Clock::time_point now);

private:
    struct Entry
    {
        std::optional<Clock::time_point>     started;
        bool                                 in_flight{false};
        std::optional<Clock::time_point>     answered;  // last time the host answered
        std::optional<Wall::time_point>      connected_wall;
        std::optional<Clock::time_point>     failed;    // last attempt that got no answer
        bool                                 key_refused{false}; // in that attempt
        // From the last answer.
        std::optional<std::vector<HostLane>> loaded;
        std::optional<KlipperState>          klipper;
        std::optional<HostJob>               last_job;
        std::optional<HostCamera>            camera;
    };

    mutable std::mutex           m_mutex;
    std::map<std::string, Entry> m_entries;
};

} // namespace Slic3r::GUI::JusPrin::Printers
