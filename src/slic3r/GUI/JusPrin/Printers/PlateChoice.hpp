#pragma once

// Which printers OrcaSlicer gives a choice of plate. GUI-free so the rule is
// testable on its own.

#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <algorithm>
#include <string>

namespace Slic3r::GUI::JusPrin::Printers {

// OrcaSlicer's rule (Sidebar::update_presets, PlateSettingsDialog): a Bambu
// Lab printer, or one whose profile turns on support_multi_bed_types. For any
// other printer the sidebar hides the plate list and selects the printer's one
// plate again each time it follows the printer, so another plate set there
// goes back by itself, and the bed temperature with it.
//
// PresetBundle::is_bbl_vendor answers for the selected printer only; this asks
// the same of any printer, by the same lookup.
inline bool offers_plate_choice(const PresetBundle& bundle, const Preset& printer)
{
    if (const auto* multi = printer.config.option<ConfigOptionBool>("support_multi_bed_types"); multi != nullptr && multi->value)
        return true;
    const auto* model = printer.config.option<ConfigOptionString>("printer_model");
    const auto  bambu = bundle.vendors.find("BBL");
    return model != nullptr && bambu != bundle.vendors.end() &&
           std::any_of(bambu->second.models.begin(), bambu->second.models.end(),
                       [model](const VendorProfile::PrinterModel& known) { return known.name == model->value; });
}

// The plate OrcaSlicer selects for a printer without a choice. The bundle is
// only for Bambu Lab models, which always have one, and would be read for the
// selected printer rather than this one.
inline BedType only_plate(Preset printer) { return printer.get_default_bed_type(nullptr); }

} // namespace Slic3r::GUI::JusPrin::Printers
