// Libslic3r reads SVG through these, and each test program carries them once.
#define NANOSVG_IMPLEMENTATION
#include "nanosvg/nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvg/nanosvgrast.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "slic3r/GUI/JusPrin/Workspace/OrcaGeometry.hpp"
#include "slic3r/GUI/JusPrin/Workspace/OrcaSettingDefinitions.hpp"
#include "slic3r/GUI/JusPrin/Workspace/SettingsSupport.hpp"
#include "slic3r/GUI/JusPrin/Workspace/Workspace.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI::JusPrin::Workspace;
using Catch::Matchers::ContainsSubstring;

// What the model reads when a tool call is refused says which rule the call
// broke, not that one of several was.

TEST_CASE("a feature handle that finds nothing says which part of it is wrong", "[refusals]")
{
    Model        model;
    ModelObject& cube  = *model.add_object();
    cube.name          = "cube";
    ModelVolume& solid = *cube.add_volume(make_cube(10, 10, 10));
    ModelVolume& hole  = *cube.add_volume(make_cube(2, 2, 2), ModelVolumeType::NEGATIVE_VOLUME);
    hole.name          = "pocket";

    const std::size_t own    = cube.id().id;
    const auto        handle = [&](std::uint64_t revision, std::uint64_t object, std::size_t volume, int plane) {
        return feature_handle({revision, object, volume, plane, 0});
    };
    FoundFeature found;
    REQUIRE(find_feature(handle(7, own, 0, 0), cube, 7, found).succeeded());
    CHECK(found.volume == &solid);

    const auto refused = [&](const std::string& text) {
        FoundFeature        none;
        const CommandResult result = find_feature(text, cube, 7, none);
        CHECK_FALSE(result.succeeded());
        return result;
    };
    CHECK_THAT(refused("top face").message, ContainsSubstring("is not a feature handle"));
    CHECK_THAT(refused(handle(7, own + 100, 0, 0)).message, ContainsSubstring("is a feature of object " + std::to_string(own + 100)));
    CHECK(refused(handle(6, own, 0, 0)).error == WorkspaceError::FeatureExpired);
    CHECK_THAT(refused(handle(7, own, 5, 0)).message, ContainsSubstring("names part 5, and \"cube\" has 2"));
    CHECK_THAT(refused(handle(7, own, 1, 0)).message, ContainsSubstring("is on \"pocket\", which is not a solid part"));
    CHECK_THAT(refused(handle(7, own, 0, 99)).message, ContainsSubstring("\"cube\" has no feature at"));
}

TEST_CASE("a refused setting value is followed by the values it takes", "[refusals]")
{
    const SettingDefinition density = setting_definition("sparse_infill_density");
    REQUIRE((density.min && density.max));
    CHECK(setting_limits(density) == " It takes 0 to 100.");
    CHECK_THAT(setting_limits(setting_definition("seam_position")), ContainsSubstring("It takes one of: ") && ContainsSubstring("aligned"));
    SettingDefinition open;
    CHECK(setting_limits(open).empty());
    open.min = 0.5;
    CHECK(setting_limits(open) == " It takes 0.5 or more.");
}

TEST_CASE("a stale settings preview names the setting that changed", "[refusals]")
{
    const SettingChange walls{"wall_loops", "2", "4"}, height{"layer_height", "0.2", "0.3"};
    CHECK(previewed_setting_changed(walls, "3") == "wall_loops was 2 when it was previewed and is 3 now. Read and preview again.");
    CHECK(previewed_setting_changed(walls, std::nullopt) ==
          "wall_loops was 2 when it was previewed and is gone now. Read and preview again.");
    CHECK_FALSE(preview_mismatch({walls, height}, {walls, height}));
    CHECK(preview_mismatch({walls}, {SettingChange{"wall_loops", "2", "5"}}) ==
          "The patch no longer matches its preview: it now changes wall_loops from 2 to 5, and the preview said it changes "
          "wall_loops from 2 to 4. Preview again.");
    CHECK_THAT(preview_mismatch({walls}, {walls, height}).value(),
               ContainsSubstring("it now changes layer_height from 0.2 to 0.3") && ContainsSubstring("the preview said it changes nothing more"));
}
