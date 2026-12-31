#include "HostLanes.hpp"

#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <stdexcept>

namespace Slic3r::GUI::JusPrin::Printers {

using nlohmann::json;

namespace {

// The field when it is a string, as upstream's safe_json_string reads it.
std::string string_field(const json& object, const char* key)
{
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? found->get<std::string>() : std::string();
}

std::string string_at(const json& list, std::size_t index)
{
    return index < list.size() && list[index].is_string() ? list[index].get<std::string>() : std::string();
}

int int_at(const json& list, std::size_t index)
{
    return index < list.size() && list[index].is_number() ? list[index].get<int>() : 0;
}

std::optional<json> parse(const std::string& body)
{
    json parsed = json::parse(body, nullptr, /*allow_exceptions=*/false, /*ignore_comments=*/true);
    if (parsed.is_discarded() || !parsed.is_object())
        return std::nullopt;
    return parsed;
}

double number_field(const json& object, const char* key)
{
    const auto found = object.find(key);
    return found != object.end() && found->is_number() ? found->get<double>() : 0.;
}

// The reply's `result` object, or nothing.
std::optional<json> result_of(const std::string& body)
{
    auto reply = parse(body);
    if (!reply)
        return std::nullopt;
    const auto result = reply->find("result");
    if (result == reply->end() || !result->is_object())
        return std::nullopt;
    return *result;
}

// `url` made absolute. Moonraker's own sample paths ("/webcam/?action=stream")
// are relative to the web server in front of it, which Mainsail and Fluidd
// load from, on the default port: so a path keeps the host's scheme and name
// and drops a port such as Moonraker's 7125.
std::string camera_url(const std::string& url, const std::string& web_origin)
{
    if (url.empty() || url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0)
        return url;
    const size_t scheme = web_origin.find("://");
    const size_t start  = scheme == std::string::npos ? 0 : scheme + 3;
    std::string  origin = web_origin.substr(0, web_origin.find('/', start));
    if (const size_t port = origin.find(':', start); port != std::string::npos && origin.find(']', start) == std::string::npos)
        origin = origin.substr(0, port);
    return origin + (url.front() == '/' ? "" : "/") + url;
}

} // namespace

std::string lane_colour(const std::string& raw)
{
    std::string value = raw;
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), [](unsigned char c) { return !std::isspace(c); }));
    if (value.rfind("0x", 0) == 0 || value.rfind("0X", 0) == 0)
        value = value.substr(2);
    if (!value.empty() && value.front() == '#')
        value = value.substr(1);
    // Upstream keeps the hex digits and drops the rest, so "#None" is not a
    // colour; neither is anything that does not come to six or eight digits.
    std::string digits;
    for (const unsigned char c : value)
        if (std::isxdigit(c))
            digits.push_back(static_cast<char>(std::toupper(c)));
    if (digits.size() != 6 && digits.size() != 8)
        return {};
    return "#" + digits.substr(0, 6);
}

std::optional<UnitReport> parse_lane_data(const std::string& body)
{
    const auto reply = parse(body);
    if (!reply)
        return std::nullopt;
    const auto result = reply->find("result");
    if (result == reply->end() || !result->is_object())
        return std::nullopt;
    const auto value = result->find("value");
    if (value == result->end() || !value->is_object())
        return std::nullopt;

    UnitReport report;
    for (const auto& [key, lane] : value->items()) {
        if (!lane.is_object())
            continue;
        const std::string number = string_field(lane, "lane");
        int               index  = -1;
        try {
            index = number.empty() ? -1 : std::stoi(number);
        } catch (const std::exception&) {
            index = -1;
        }
        if (index < 0)
            continue;
        report.unit = true;
        const std::string material = string_field(lane, "material");
        if (!material.empty())
            report.loaded.push_back(HostLane{index, material, lane_colour(string_field(lane, "color"))});
    }
    std::sort(report.loaded.begin(), report.loaded.end(),
              [](const HostLane& a, const HostLane& b) { return a.index < b.index; });
    return report;
}

std::optional<UnitReport> parse_happy_hare(const std::string& body)
{
    const auto reply = parse(body);
    if (!reply)
        return std::nullopt;
    const auto result = reply->find("result");
    if (result == reply->end() || !result->is_object())
        return std::nullopt;
    const auto status = result->find("status");
    if (status == result->end() || !status->is_object())
        return std::nullopt;

    UnitReport report;
    const auto mmu = status->find("mmu");
    // Klipper leaves out an object it does not have, and Happy Hare not
    // installed leaves an empty one.
    if (mmu == status->end() || !mmu->is_object() || mmu->empty())
        return report;
    const auto gates = mmu->find("num_gates");
    if (gates == mmu->end() || !gates->is_number() || gates->get<int>() <= 0)
        return report;
    const auto list = [&mmu](const char* key) {
        const auto found = mmu->find(key);
        return found == mmu->end() ? json::array() : *found;
    };
    const json gate_status = list("gate_status"), gate_material = list("gate_material"), gate_color = list("gate_color"),
               gate_temperature = list("gate_temperature");
    if (!gate_status.is_array() || !gate_material.is_array() || !gate_color.is_array() || !gate_temperature.is_array())
        return report;

    report.unit = true;
    const int count = gates->get<int>();
    for (int gate = 0; gate < count; ++gate) {
        // -1 unknown, 0 empty, 1 or 2 available.
        if (int_at(gate_status, gate) <= 0)
            continue;
        const std::string material = string_at(gate_material, gate);
        if (!material.empty())
            report.loaded.push_back(HostLane{gate, material, lane_colour(string_at(gate_color, gate))});
    }
    return report;
}

std::optional<KlipperState> parse_klipper_state(const std::string& body)
{
    const auto result = result_of(body);
    if (!result)
        return std::nullopt;
    const auto status = result->find("status");
    if (status == result->end() || !status->is_object())
        return std::nullopt;
    const auto object = [&status](const char* key) {
        const auto found = status->find(key);
        return found != status->end() && found->is_object() ? *found : json::object();
    };
    // Klipper always answers for webhooks; a reply without it is not this
    // query's.
    if (const auto webhooks = status->find("webhooks"); webhooks == status->end() || !webhooks->is_object())
        return std::nullopt;
    const json webhooks = object("webhooks"), print_stats = object("print_stats"), display = object("display_status");
    KlipperState state;
    state.klippy         = string_field(webhooks, "state");
    // Klipper's message runs on into advice over several lines; its first
    // line is the reason.
    state.klippy_message = string_field(webhooks, "state_message");
    state.klippy_message = state.klippy_message.substr(0, state.klippy_message.find('\n'));
    state.print          = string_field(print_stats, "state");
    state.filename       = string_field(print_stats, "filename");
    state.message        = string_field(print_stats, "message");
    state.print_duration = number_field(print_stats, "print_duration");
    if (const auto progress = display.find("progress"); progress != display.end() && progress->is_number())
        state.progress = std::clamp(progress->get<double>(), 0., 1.);
    return state;
}

std::optional<HostJob> parse_last_job(const std::string& body)
{
    const auto result = result_of(body);
    if (!result)
        return std::nullopt;
    const auto jobs = result->find("jobs");
    if (jobs == result->end() || !jobs->is_array() || jobs->empty() || !jobs->front().is_object())
        return std::nullopt;
    const json& newest = jobs->front();
    HostJob     job;
    job.filename = string_field(newest, "filename");
    job.status   = string_field(newest, "status");
    job.end_time = number_field(newest, "end_time");
    if (const auto metadata = newest.find("metadata"); metadata != newest.end() && metadata->is_object())
        job.estimated_time = number_field(*metadata, "estimated_time");
    return job;
}

std::optional<HostCamera> parse_webcams(const std::string& body, const std::string& web_origin)
{
    const auto result = result_of(body);
    if (!result)
        return std::nullopt;
    const auto webcams = result->find("webcams");
    if (webcams == result->end() || !webcams->is_array())
        return std::nullopt;
    for (const json& webcam : *webcams) {
        if (!webcam.is_object())
            continue;
        if (const auto enabled = webcam.find("enabled"); enabled != webcam.end() && enabled->is_boolean() && !enabled->get<bool>())
            continue;
        // The services that serve a stream as MJPEG; WebRTC, HLS and the
        // like need a player, so only their snapshot can show. The adaptive
        // MJPEG service is Mainsail refreshing the snapshot itself.
        const std::string service = string_field(webcam, "service");
        const bool        mjpeg   = service.empty() || service == "mjpegstreamer" || service == "uv4l-mjpeg";
        HostCamera        camera;
        camera.stream_url   = mjpeg ? camera_url(string_field(webcam, "stream_url"), web_origin) : std::string();
        camera.snapshot_url = camera_url(string_field(webcam, "snapshot_url"), web_origin);
        if (!camera.stream_url.empty() || !camera.snapshot_url.empty())
            return camera;
    }
    return std::nullopt;
}

HostReading parse_flashforge_detail(const std::string& body)
{
    HostReading reading;
    const auto  reply = parse(body);
    if (!reply) {
        reading.failure = "Flashforge's local API sent a reply that is not a JSON object";
        return reading;
    }
    // The request carries nothing but the serial number and the access code,
    // so an error is the printer refusing one of them, with HTTP 200: "SN is
    // different".
    if (const double code = number_field(*reply, "code"); code != 0.) {
        reading.failure     = "Flashforge's local API answered error " + std::to_string(static_cast<int>(code)) + ": " + string_field(*reply, "message");
        reading.key_refused = true;
        return reading;
    }
    const auto found = reply->find("detail");
    if (found == reply->end() || !found->is_object()) {
        reading.failure = "Flashforge's local API sent a reply without the printer's details";
        return reading;
    }
    const json& detail = *found;
    reading.reached    = true;

    // The values FlashForge's own slicer lists for `status` (FlashNetwork.h),
    // grouped as it words them (FFUtils::convertStatus).
    const std::string status = string_field(detail, "status");
    std::string       print;
    if (status == "printing" || status == "canceling")
        print = "printing";
    else if (status == "pause" || status == "pausing")
        print = "paused";
    else if (status == "ready" || status == "completed" || status == "cancel")
        print = "standby";
    if (!print.empty()) {
        KlipperState state;
        state.klippy         = "ready";
        state.print          = print;
        state.filename       = string_field(detail, "printFileName");
        state.print_duration = number_field(detail, "printDuration");
        const auto number    = [&detail](const char* key) -> std::optional<double> {
            const auto value = detail.find(key);
            return value != detail.end() && value->is_number() ? std::optional<double>(value->get<double>()) : std::nullopt;
        };
        if (const auto progress = number("printProgress"))
            state.progress = std::clamp(*progress, 0., 1.);
        state.nozzle_temperature = number("rightTemp"); // the only nozzle, on a printer with one
        state.bed_temperature    = number("platTemp");

        HostJob job;
        job.filename = state.filename;
        if (print != "standby") {
            job.status = "in_progress";
            // The printer gives the time left; a job holds the whole.
            if (const double left = number_field(detail, "estimatedTime"); left > 0.)
                job.estimated_time = state.print_duration + left;
        } else if (status == "completed")
            job.status = "completed";
        else if (status == "cancel")
            job.status = "cancelled";
        if (!job.status.empty())
            reading.last_job = std::move(job);
        reading.klipper = std::move(state);
    }

    // The material station's slots, or without one what each nozzle is fed.
    std::vector<HostLane> loaded;
    const auto truthy = [](const json& object, const char* key) {
        const auto value = object.find(key);
        return value != object.end() && ((value->is_boolean() && value->get<bool>()) || (value->is_number() && value->get<double>() != 0.));
    };
    if (truthy(detail, "hasMatlStation")) {
        if (const auto station = detail.find("matlStationInfo"); station != detail.end() && station->is_object())
            if (const auto slots = station->find("slotInfos"); slots != station->end() && slots->is_array())
                for (std::size_t i = 0; i < slots->size(); ++i) {
                    const json& slot = (*slots)[i];
                    if (!slot.is_object() || !truthy(slot, "hasFilament"))
                        continue;
                    if (const std::string material = string_field(slot, "materialName"); !material.empty())
                        loaded.push_back(HostLane{static_cast<int>(i), material, lane_colour(string_field(slot, "materialColor"))});
                }
    } else {
        int index = 0;
        for (const char* key : {"rightFilamentType", "leftFilamentType"}) {
            if (const std::string material = string_field(detail, key); !material.empty())
                loaded.push_back(HostLane{index, material, {}});
            ++index;
        }
    }
    reading.loaded = std::move(loaded);
    return reading;
}

HostActivity host_activity(const KlipperState& state)
{
    if (state.klippy == "startup")
        return HostActivity::Starting;
    // A print stopped by a shutdown still says "paused" or "printing": with
    // Klipper down, nothing is.
    if (state.klippy != "ready")
        return HostActivity::KlipperDown;
    if (state.print == "printing")
        return HostActivity::Printing;
    if (state.print == "paused")
        return HostActivity::Paused;
    return HostActivity::Ready;
}

ListedActivity listed_activity(const HostStatus& status)
{
    if (status.link == HostLink::Unreachable)
        return status.key_refused ? ListedActivity::KeyRefused : ListedActivity::Offline;
    if (status.link != HostLink::Reachable || !status.klipper)
        return ListedActivity::Unknown;
    switch (host_activity(*status.klipper)) {
    case HostActivity::Ready: return ListedActivity::Idle;
    case HostActivity::Printing: return ListedActivity::Printing;
    case HostActivity::Paused: return ListedActivity::Paused;
    case HostActivity::Starting: return ListedActivity::Unknown;
    case HostActivity::KlipperDown: return ListedActivity::KlipperStopped;
    }
    return ListedActivity::Unknown;
}

HostStatus HostReadings::status(const std::string& key, Clock::time_point now) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_entries.find(key);
    if (found == m_entries.end())
        return {};
    const Entry& entry    = found->second;
    const auto   is_fresh = [now](const std::optional<Clock::time_point>& at) { return at && now - *at < kHostReadingFresh; };
    HostStatus   status;
    status.last_connected = entry.connected_wall;
    if (is_fresh(entry.answered)) {
        status.link     = HostLink::Reachable;
        status.loaded   = entry.loaded;
        status.klipper  = entry.klipper;
        status.last_job = entry.last_job;
        status.camera   = entry.camera;
    } else if (is_fresh(entry.failed) && (!entry.answered || *entry.failed > *entry.answered)) {
        status.link        = HostLink::Unreachable;
        status.key_refused = entry.key_refused;
    }
    return status;
}

bool HostReadings::begin(const std::string& key, Clock::time_point now)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Entry& entry = m_entries[key];
    if (entry.in_flight || (entry.started && now - *entry.started < kHostPollInterval))
        return false;
    entry.in_flight = true;
    entry.started   = now;
    return true;
}

namespace {

// A reading's key holds the printer's name, its address, its API key and its
// CA file, one to a line (HostLaneReader.cpp): the log names the first two.
std::string printer_named_by(const std::string& key)
{
    const std::size_t name_end    = key.find('\n');
    const std::size_t address_end = name_end == std::string::npos ? name_end : key.find('\n', name_end + 1);
    if (name_end == std::string::npos)
        return key;
    return key.substr(0, name_end) + " at " + key.substr(name_end + 1, address_end == std::string::npos ? address_end : address_end - name_end - 1);
}

} // namespace

void HostReadings::finish(const std::string& key, HostReading reading, Clock::time_point now, Wall::time_point wall)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Entry& entry    = m_entries[key];
    entry.in_flight = false;
    if (reading.reached) {
        entry.answered = now;
        if (!reading.klipper || (host_activity(*reading.klipper) != HostActivity::KlipperDown &&
                                 host_activity(*reading.klipper) != HostActivity::Starting))
            entry.connected_wall = wall;
        entry.loaded        = std::move(reading.loaded);
        entry.klipper       = std::move(reading.klipper);
        entry.last_job      = std::move(reading.last_job);
        entry.camera        = std::move(reading.camera);
    } else {
        // Polled every few seconds: a line when it stops answering, not one per
        // poll.
        if (!entry.failed || (entry.answered && *entry.answered > *entry.failed))
            BOOST_LOG_TRIVIAL(warning) << "JusPrin print host " << printer_named_by(key) << " stopped answering: " << reading.failure;
        entry.failed      = now;
        entry.key_refused = reading.key_refused;
    }
}

void HostReadings::note_answered(const std::string& key, Clock::time_point now)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_entries[key].answered = now;
}

} // namespace Slic3r::GUI::JusPrin::Printers
