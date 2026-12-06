#include "PrinterDiscovery.hpp"
#include "PrinterSetupTypes.hpp"
#include "libslic3r/AppConfig.hpp"

#include "slic3r/GUI/DeviceCore/DevBed.h"
#include "slic3r/GUI/DeviceCore/DevExtruderSystem.h"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/JusPrin/Testing/FakeBambuAgent.hpp"
#include "slic3r/Utils/NetworkAgentFactory.hpp"

#include <algorithm>
#include <chrono>

namespace Slic3r::GUI::JusPrin::PrinterSetup {

namespace {

// "#RRGGBB", or empty when the tray reported no colour: upstream decodes a
// missing colour as white, which would draw a white spool nobody loaded.
std::string reported_colour(const DevAmsTray& tray)
{
    return tray.color.empty() ? std::string() : std::string(tray.get_color().GetAsString(wxC2S_HTML_SYNTAX).ToUTF8());
}

// The nozzle and the loaded spools, as the device last reported them. The
// plate is not among them: MachineObject carries no build-plate type.
void read_reported_hardware(MachineObject& machine, DiscoveredPrinter& printer)
{
    if (const DevExtderSystem* extruders = machine.GetExtderSystem()) {
        printer.nozzle_diameter = extruders->GetNozzleDiameter(0);
        if (extruders->GetTotalExtderCount() > 0 && machine.is_connected())
            printer.nozzle_temperature = extruders->GetNozzleTempCurrent(0);
    }
    if (DevBed* bed = machine.GetBed(); bed != nullptr && machine.is_connected())
        printer.bed_temperature = bed->GetBedTemp();
    if (machine.is_in_printing()) {
        printer.progress_percent = machine.mc_print_percent;
        printer.job              = machine.subtask_name;
    }
    const std::shared_ptr<DevFilaSystem> filaments = machine.GetFilaSystem();
    if (!filaments) return;
    for (const auto& [ams_id, ams] : filaments->GetAmsList()) {
        if (!ams) continue;
        if (printer.ams_name.empty())
            printer.ams_name = ams->GetAmsType() == DevAms::AMS_LITE ? "AMS lite" : "AMS";
        for (const auto& [tray_id, tray] : ams->GetTrays()) {
            if (!tray || !tray->is_exists) continue;
            const std::string material = tray->sub_brands.empty() ? tray->get_display_filament_type() : tray->sub_brands;
            if (material.empty()) continue;
            printer.spools.push_back({(tray->is_bbl ? "Bambu " : "") + material, reported_colour(*tray),
                                      tray->get_display_filament_type()});
        }
    }
    // The external spool holder, which a printer without an AMS feeds from.
    for (const DevAmsTray& tray : machine.vt_slot) {
        if (!tray.is_exists || tray.get_display_filament_type().empty()) continue;
        const std::string material = tray.sub_brands.empty() ? tray.get_display_filament_type() : tray.sub_brands;
        printer.spools.push_back({(tray.is_bbl ? "Bambu " : "") + material, reported_colour(tray),
                                  tray.get_display_filament_type()});
    }
}

} // namespace

bool has_verified_printer_connection(const std::string& device_id)
{
    return !device_id.empty() && wxGetApp().app_config->get("jusprin_verified_connections", device_id) == "true";
}

bool has_recent_printer_data(MachineObject& machine)
{
    const auto observed = machine.is_lan_mode_printer() ? machine.last_lan_msg_time_ : machine.last_cloud_msg_time_;
    return machine.m_push_count > 0 && machine.is_connected() &&
           std::chrono::system_clock::now() - observed < std::chrono::seconds(30);
}

namespace {

DiscoveredPrinter snapshot(const std::string& id, MachineObject& machine, const MachineObject* selected)
{
    DiscoveredPrinter printer{id, machine.get_dev_name(), machine.get_dev_ip(), machine.printer_type,
                              machine.connection_type(), has_recent_printer_data(machine)};
    // Upstream's own predicate, never a copy of it: the list of states that
    // count as printing has been got wrong here before.
    printer.activity = !printer.connected              ? PrinterActivity::Offline :
                       machine.is_in_printing()         ? PrinterActivity::Printing :
                                                          PrinterActivity::Idle;
    printer.observed_at_ms = last_heard_ms(machine.last_lan_msg_time_, machine.last_cloud_msg_time_);
    printer.model_reported = machine.printer_agent_id == BBL_PRINTER_AGENT_ID ||
                             machine.printer_agent_id == JUSPRIN_FAKE_BAMBU_AGENT_ID;
    printer.selected = &machine == selected;
    read_reported_hardware(machine, printer);
    return printer;
}

void sort_printers(std::vector<DiscoveredPrinter>& printers)
{
    std::sort(printers.begin(), printers.end(), [](const DiscoveredPrinter& a, const DiscoveredPrinter& b) {
        if (a.connected != b.connected) return a.connected > b.connected;
        if (a.name != b.name) return a.name < b.name;
        return a.stable_id < b.stable_id;
    });
}

} // namespace

std::vector<DiscoveredPrinter> discover_printers(bool include_unreachable)
{
    std::vector<DiscoveredPrinter> result;
    DeviceManager* devices = wxGetApp().getDeviceManager();
    if (!devices) return result;
    const MachineObject* selected = devices->get_selected_machine();
    for (const auto& [id, machine] : devices->get_my_machine_list()) {
        if (!machine) continue;
        const bool reachable = machine->is_online() || machine->is_connected();
        if (!reachable && !include_unreachable) continue;
        result.push_back(snapshot(id, *machine, selected));
    }
    sort_printers(result);
    return result;
}

std::vector<DiscoveredPrinter> discover_nearby_printers()
{
    std::vector<DiscoveredPrinter> result;
    DeviceManager* devices = wxGetApp().getDeviceManager();
    if (!devices) return result;
    const MachineObject* selected = devices->get_selected_machine();
    // What the network search answered, with or without an access code,
    // and the printers bound to the signed-in account: the candidates
    // OrcaPrinterBackend::connection() offers, by the same test.
    auto machines = devices->get_local_machinelist();
    for (const auto& [id, machine] : devices->get_my_cloud_machine_list())
        machines[id] = machine;
    for (const auto& [id, machine] : machines) {
        if (!machine || (machine->is_lan_mode_printer() && !machine->is_avaliable())) continue;
        if (!machine->is_lan_mode_printer() && !machine->is_online()) continue;
        result.push_back(snapshot(id, *machine, selected));
    }
    sort_printers(result);
    return result;
}

} // namespace Slic3r::GUI::JusPrin::PrinterSetup
