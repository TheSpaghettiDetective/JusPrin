#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

#include "../jusprin_support/CommaLocale.hpp"
#include "slic3r/GUI/JusPrin/PrinterSetup/PrinterBackend.hpp"
#include "slic3r/GUI/JusPrin/PrinterSetup/PrinterCatalog.hpp"
#include "slic3r/GUI/JusPrin/PrinterSetup/PrinterSetupTypes.hpp"

using namespace Slic3r::GUI::JusPrin::PrinterSetup;

namespace {

const CatalogPrinter& printer(const std::vector<CatalogPrinter>& printers, const std::string& id)
{
    const auto found = std::find_if(printers.begin(), printers.end(), [&id](const CatalogPrinter& p) { return p.id == id; });
    REQUIRE(found != printers.end());
    return *found;
}

} // namespace

// Profiles write sizes as "0.4" whatever language the app runs in, and the
// app runs with the C library set to the person's language, where "0.4"
// reads as 0 to a locale-aware parser.
TEST_CASE("printer nozzle sizes and bed sizes read the same in a language that writes 0,4", "[PrinterCatalog]")
{
    CommaLocale comma;
    if (!comma.active())
        SKIP("No comma-decimal locale is installed on this machine.");

    const std::vector<CatalogPrinter> printers = PrinterCatalog::load(std::string(JUSPRIN_SOURCE_DIR) + "/resources").panel_printers();

    // Its profiles declare 0.25, 0.4, 0.6 and 0.8 mm.
    const CatalogPrinter& creator = printer(printers, "Flashforge/Flashforge Creator 5 Pro");
    const std::vector<double> declared{0.25, 0.4, 0.6, 0.8};
    REQUIRE(creator.nozzles.size() == declared.size());
    for (std::size_t i = 0; i < declared.size(); ++i)
        CHECK_THAT(creator.nozzles[i], Catch::Matchers::WithinAbs(declared[i], 1e-9));

    const auto without_sizes = std::count_if(printers.begin(), printers.end(), [](const CatalogPrinter& p) { return p.nozzles.empty(); });
    CHECK(without_sizes == 0);

    // Its printable area runs to 233.5 x 228 mm.
    CHECK(printer(printers, "OpenEYE/OpenEYE Peacock V2").build_volume == "233.5 × 228 × 200 mm");
}

TEST_CASE("a printer is last heard when its last message came, and never when none has", "[PrinterSetup]")
{
    using std::chrono::system_clock;
    const system_clock::time_point never{};
    const system_clock::time_point lan{std::chrono::milliseconds(1789000000000)};
    const system_clock::time_point cloud{std::chrono::milliseconds(1789000005000)};

    // A device entry the app made but nothing on it ever spoke.
    CHECK(last_heard_ms(never, never) == 0);
    CHECK(last_heard_ms(lan, never) == 1789000000000);
    CHECK(last_heard_ms(never, cloud) == 1789000005000);
    // The later of the two ways it can speak.
    CHECK(last_heard_ms(lan, cloud) == 1789000005000);
    CHECK(last_heard_ms(cloud, lan) == 1789000005000);
}
