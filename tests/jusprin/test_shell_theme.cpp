// Contract tests for ShellTheme, the fork-owned reader of
// resources/jusprin/ui/design-tokens.json. The metrics and text roles it
// exposes are what the shell widgets size and type themselves with, so the
// real token file is parsed here and a malformed one must be refused.

#include <catch2/catch_all.hpp>
#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/JusPrin/Canvas/ViewportToolStrip.hpp"
#include "slic3r/GUI/JusPrin/Shell/HeaderControls.hpp"
#include "slic3r/GUI/JusPrin/Shell/PrinterFilamentChip.hpp"
#include "slic3r/GUI/JusPrin/Shell/ShellRecipes.hpp"
#include "slic3r/GUI/JusPrin/Shell/ShellTheme.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"
#include "slic3r/GUI/Widgets/Label.hpp"
#include "libslic3r/Utils.hpp"

#include <wx/frame.h>
#include <wx/init.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Slic3r::GUI::JusPrin;
namespace fs = std::filesystem;

namespace {

const std::string packaged_token_path = std::string(JUSPRIN_SOURCE_DIR) + "/resources/jusprin/ui/design-tokens.json";

ShellTheme load_packaged_theme()
{
    Slic3r::set_resources_dir(std::string(JUSPRIN_SOURCE_DIR) + "/resources");
    return ShellTheme::load_from_resources();
}

// wx started as the app starts it: GUI_App::on_init_inner registers the fonts
// the app ships before any window exists, so text here is measured in the
// face people see. Without them Windows falls back to MS Shell Dlg, drawn at
// these sizes by a bitmap face that has one size for both 10 px and 12 px.
struct AppWx
{
    wxInitializer wx;
    AppWx()
    {
        REQUIRE(wx.IsOk());
        // Once per process, before any text is measured, as in the app.
        static const bool fonts_registered = [] {
            Slic3r::set_resources_dir(std::string(JUSPRIN_SOURCE_DIR) + "/resources");
            ::Label::initSysFont();
            return true;
        }();
        (void) fonts_registered;
    }
};

// The packaged token text with one substring swapped, to break exactly one thing.
std::string packaged_tokens_with(const std::string& from, const std::string& to)
{
    std::ifstream packaged(packaged_token_path);
    REQUIRE(packaged.is_open());
    std::string tokens((std::istreambuf_iterator<char>(packaged)), std::istreambuf_iterator<char>());
    const auto at = tokens.find(from);
    REQUIRE(at != std::string::npos);
    return tokens.replace(at, from.size(), to);
}

// The packaged token text with one token's value replaced. `path` names the
// token and the objects around it, each found after the one before, so the
// edit lands on that token whatever the file's layout or its other values.
std::string packaged_tokens_with_value(const std::vector<std::string>& path, const std::string& value)
{
    std::ifstream packaged(packaged_token_path);
    REQUIRE(packaged.is_open());
    std::string tokens((std::istreambuf_iterator<char>(packaged)), std::istreambuf_iterator<char>());
    std::size_t at = 0;
    for (const std::string& key : path) {
        const std::string quoted = "\"" + key + "\":";
        at = tokens.find(quoted, at);
        INFO("token key " << key);
        REQUIRE(at != std::string::npos);
        at += quoted.size();
    }
    const std::size_t end = tokens.find_first_of(",}\n", at);
    REQUIRE(end != std::string::npos);
    return tokens.replace(at, end - at, " " + value);
}

// A resources directory holding one token file with the given content, so a
// parse failure can be provoked without touching the packaged file. The
// process's resources directory is put back when it goes, so no later case
// reads a deleted folder.
class ScratchResources
{
public:
    explicit ScratchResources(const std::string& tokens)
        : m_dir(fs::temp_directory_path() / ("jusprin-shell-theme-" + std::to_string(std::random_device{}())))
        , m_previous(Slic3r::resources_dir())
    {
        fs::create_directories(m_dir / "jusprin" / "ui");
        std::ofstream(m_dir / "jusprin" / "ui" / "design-tokens.json") << tokens;
        Slic3r::set_resources_dir(m_dir.string());
    }
    ~ScratchResources()
    {
        Slic3r::set_resources_dir(m_previous);
        fs::remove_all(m_dir);
    }

private:
    fs::path    m_dir;
    std::string m_previous;
};

} // namespace

TEST_CASE("the packaged token file yields the documented metrics", "[shell][theme]")
{
    const ShellTheme theme = load_packaged_theme();
    const ShellMetrics& m = theme.metrics();

    CHECK(m.radius_small == 4);
    CHECK(m.radius_medium == 8);
    CHECK(m.radius_large == 12);
    CHECK(m.radius_chip == 4);
    CHECK(m.radius_full == 14);
    CHECK(m.space_half == 2);
    CHECK(m.space_1 == 4);
    CHECK(m.space_3 == 12);
    CHECK(m.space_12 == 48);
    CHECK(m.status_dot.size == 8);
    CHECK(m.group_header.height == 32);

    CHECK(m.elevation_medium.offset_x == 0);
    CHECK(m.elevation_medium.offset_y == 4);
    CHECK(m.elevation_medium.blur == 12);
    CHECK(m.elevation_medium.spread == 0);
    // Black at 0.12 opacity in light mode and 0.32 in dark, as alpha.
    CHECK(theme.palette(false).elevation_medium == wxColour(0, 0, 0, 31));
    CHECK(theme.palette(true).elevation_medium == wxColour(0, 0, 0, 82));
    // elevation.subtle: black at 0.08 in light mode and 0.24 in dark.
    CHECK(theme.palette(false).elevation_subtle == wxColour(0, 0, 0, 20));
    CHECK(theme.palette(true).elevation_subtle == wxColour(0, 0, 0, 61));

    CHECK(m.chip.height == 28);
    CHECK(m.chip.radius == 4);
    CHECK(m.menu_row.height == 36);
    CHECK(m.menu_row.radius == 0);
    CHECK(m.menu_row.side_inset == 0);
    CHECK(m.popover.padding_y == 8);
    CHECK(m.popover.row_gap == 2);
    CHECK(m.popover.radius == 8);
    CHECK(m.popover.border_width == 1);
    CHECK(m.status_row.height == 34);
    CHECK(m.agent_pane.width == 429);
    CHECK(m.agent_pane.min_width == 320);
    CHECK(m.agent_pane.workspace_min_width == 320);
    CHECK(m.agent_pane.resize_handle_width == 8);
    CHECK(m.agent_pane.resize_handle_line_width == 2);
    CHECK(m.left_pane.width == 200);
    CHECK(m.left_pane.min_width == 160);
    CHECK(m.left_pane.padding_y == 10);
    CHECK(m.left_pane.tab_height == 36);
    CHECK(m.left_pane.tab_indicator_height == 2);
    CHECK(m.left_pane.list_padding_y == 8);
    CHECK(m.left_pane.row_gap == 2);
    CHECK(m.left_pane.row_padding_x == 8);
    CHECK(m.left_pane.row_padding_y == 6);
    CHECK(m.left_pane.plate_row_height == 32);
    CHECK(m.left_pane.object_row_height == 36);
    CHECK(m.left_pane.object_indent == 20);
    CHECK(m.left_pane.glyph_size == 16);
    CHECK(m.left_pane.plate_gap == 8);
    CHECK(m.left_pane.object_gap == 4);
    CHECK(m.left_pane.summary_indent == 32);
    CHECK(m.left_pane.summary_padding_bottom == 6);
    CHECK(m.left_pane.add_plate_padding_top == 8);
    CHECK(m.left_pane.add_plate_padding_bottom == 4);
    CHECK(m.left_pane.add_plate_padding_x == 12);
    CHECK(m.left_pane.add_plate_button_height == 30);
    CHECK(m.swatch.size == 24);

    CHECK(m.field.height == 26);
    CHECK(m.field.radius == 4);
    CHECK(m.field.padding_x == 8);
    CHECK(m.field.min_width == 72);
    CHECK(m.field.text_role == TextRole::Body);
    CHECK(m.field.unit_text_role == TextRole::Label);
    CHECK(m.select.height == 26);
    CHECK(m.select.chevron_size == 16);
    CHECK(m.checkbox.size == 16);
    CHECK(m.checkbox.glyph_size == 12);
    CHECK(m.checkbox.label_gap == 8);
    CHECK(m.form_row.height == 26);
    CHECK(m.form_row.gap == 8);
    CHECK(m.form_row.label_width == 96);
    CHECK(m.form_row.text_role == TextRole::Label);
    CHECK(m.tool_panel.padding == 12);
    CHECK(m.tool_panel.row_gap == 8);
    CHECK(m.tool_panel.radius == 8);
    CHECK(m.tool_panel.min_width == 220);
    CHECK(m.tool_panel.title_text_role == TextRole::Section);
    CHECK(m.print_issues.bubble_width == 288);
    CHECK(m.print_issues.list_width == 320);

    // The axis colours name the same 3D handles in both modes.
    CHECK(theme.palette(false).axis_x == wxColour(0xFF, 0x3C, 0x5B));
    CHECK(theme.palette(false).axis_y == wxColour(0x64, 0xC8, 0x18));
    CHECK(theme.palette(false).axis_z == wxColour(0x2F, 0x88, 0xE9));
    CHECK(theme.palette(true).axis_x == theme.palette(false).axis_x);
    CHECK(theme.palette(true).axis_z == theme.palette(false).axis_z);

    CHECK(m.button.icon.width == 32);
    CHECK(m.button.icon.icon_size == 16);
    CHECK(m.button.icon_compact.width == 26);
    CHECK(m.button.icon_compact.height == 26);
    CHECK(m.button.icon_compact.icon_size == 16);
    CHECK_FALSE(m.button.icon.text_role.has_value());
    CHECK(m.button.window.text_role == TextRole::Label);
    CHECK(m.button.compact.text_role == TextRole::Metadata);
    CHECK(m.button.expanded.min_height == 32);
    CHECK(m.button.primary.padding_y == 8);
    CHECK(m.button.primary.radius == 8);
    CHECK(m.button.primary.text_role == TextRole::BodySmallBold);
    CHECK(m.printer_card.column_width == 320);
    CHECK(m.printer_card.radius == 12);

    CHECK(m.button.secondary_small.height == 28);
    CHECK(m.button.secondary_small.padding_x == 12);
    CHECK(m.button.secondary_small.text_role == TextRole::BodySmall);
    CHECK(m.button.link.height == 26);
    CHECK(m.button.link.padding_x == 4);
    CHECK(m.button.link.text_role == TextRole::LabelBold);
    CHECK(m.splash.size == 480);
    CHECK(m.splash.version_top == 355);
    CHECK(m.splash.name_left == 88);
    CHECK(m.splash.name_top == 248);
    CHECK(m.splash.name_width == 304);
    CHECK(m.splash.name_height == 88);
    CHECK(m.about.width == 400);
    CHECK(m.about.lockup_height == 43);
    CHECK(m.about.name_left == 21);
    CHECK(m.about.name_top == 7);
    CHECK(m.about.name_width == 103);
    CHECK(m.about.name_height == 30);
    CHECK(m.about.help_label_width == 56);
    CHECK(m.about.copied_ms == 2000);
}

TEST_CASE("the packaged token file yields the documented text roles", "[shell][theme]")
{
    const ShellTheme theme = load_packaged_theme();

    CHECK(theme.type_style(TextRole::PageTitle).size == 24);
    CHECK(theme.type_style(TextRole::Section).weight == 700);
    CHECK(theme.type_style(TextRole::Body).size == 14);
    CHECK(theme.type_style(TextRole::Body).line_height == 20);
    CHECK(theme.type_style(TextRole::Label).weight == 400);
    CHECK(theme.type_style(TextRole::LabelBold).weight == 700);
    CHECK(theme.type_style(TextRole::BodyBold).size == 14);
    CHECK(theme.type_style(TextRole::BodySmall).size == 13);
    CHECK(theme.type_style(TextRole::BodySmall).line_height == 18);
    CHECK(theme.type_style(TextRole::BodySmallBold).weight == 700);
    CHECK(theme.type_style(TextRole::Metadata).size == 10);
    CHECK(theme.type_style(TextRole::MetadataBold).weight == 700);
}

TEST_CASE("a token file without the component section is refused", "[shell][theme]")
{
    const ScratchResources resources(packaged_tokens_with("\"component\": {", "\"components\": {"));
    CHECK_THROWS_AS(ShellTheme::load_from_resources(), std::runtime_error);
}

TEST_CASE("a token file with a fractional DIP value is refused", "[shell][theme]")
{
    const ScratchResources resources(packaged_tokens_with_value({"component", "chip", "height"}, "28.5"));
    CHECK_THROWS_WITH(ShellTheme::load_from_resources(), Catch::Matchers::ContainsSubstring("component.chip.height"));
}

TEST_CASE("the viewport tool strip takes every size from the token file", "[shell][theme]")
{
    const ShellTheme theme = load_packaged_theme();
    const ShellMetrics& m = theme.metrics();
    const StripGeometry geometry = tool_strip_geometry(m);

    // The compact icon target, and padding, gaps and inset on the spacing scale.
    CHECK(geometry.button == m.button.icon_compact.width);
    CHECK(m.button.icon_compact.width == m.button.icon_compact.height);
    CHECK(geometry.padding == m.space_1);
    CHECK(geometry.gap == m.space_1);
    CHECK(geometry.inset == m.space_3);
}

TEST_CASE("a token file with an elevation opacity above 1 is refused", "[shell][theme]")
{
    const ScratchResources resources(packaged_tokens_with_value({"elevation", "medium", "opacity", "light"}, "12"));
    CHECK_THROWS_WITH(ShellTheme::load_from_resources(), Catch::Matchers::ContainsSubstring("elevation.medium.opacity.light"));
}

TEST_CASE("fonts carry the role weight and are built once", "[shell][theme][wx]")
{
    const AppWx wx;
    const ShellTheme theme = load_packaged_theme();

    const wxFont& label = theme.font(TextRole::LabelBold);
    REQUIRE(label.IsOk());
    CHECK(label.GetWeight() == wxFONTWEIGHT_BOLD);

    const wxFont& body = theme.font(TextRole::Body);
    REQUIRE(body.IsOk());
    CHECK(body.GetWeight() == wxFONTWEIGHT_NORMAL);

    CHECK(&theme.font(TextRole::Body) == &body);

    // The build's commit hash in the About window reads in a fixed-pitch face.
    const wxFont& code = theme.code_font();
    REQUIRE(code.IsOk());
    CHECK(code.IsFixedWidth());
    CHECK(code.GetWeight() == wxFONTWEIGHT_NORMAL);
    CHECK(&theme.code_font() == &code);
}

// The recipes are how a stock wxStaticText, wxTextCtrl and OrcaSlicer Button
// take their font, colours and geometry from the theme. Each is applied to a
// real control under a frame that is never shown; no event loop runs.
TEST_CASE("the recipes dress stock controls from the theme", "[shell][theme][wx]")
{
    const AppWx wx;
    const ShellTheme    theme   = load_packaged_theme();
    const ShellPalette& palette = theme.palette(false);
    const ButtonMetrics& buttons = theme.metrics().button;

    auto* frame  = new wxFrame(nullptr, wxID_ANY, "recipes");
    auto* label  = new wxStaticText(frame, wxID_ANY, "Fixture label");
    auto* field  = new wxTextCtrl(frame, wxID_ANY);
    auto* button = new Button(frame, "Retry");

    style_label(*label, theme, TextRole::Label, palette.text_secondary);
    CHECK(label->GetFont().GetPointSize() == theme.font(TextRole::Label).GetPointSize());
    CHECK(label->GetFont().GetWeight() == wxFONTWEIGHT_NORMAL);
    CHECK(label->GetForegroundColour() == palette.text_secondary);

    style_text_field(*field, theme, palette);
    CHECK(field->GetFont().GetPointSize() == theme.font(TextRole::Body).GetPointSize());
    CHECK(field->GetBackgroundColour() == palette.surface_canvas);
    CHECK(field->GetForegroundColour() == palette.text_primary);

    REQUIRE(buttons.compact.text_role.has_value());
    style_button(*button, theme, palette, buttons.compact);
    const wxFont& compact_font = theme.font(*buttons.compact.text_role);
    CHECK(button->GetFont().GetPointSize() == compact_font.GetPointSize());
    CHECK(button->GetFont().GetWeight() == compact_font.GetWeight());
    CHECK(button->GetMinSize().y >= button->FromDIP(buttons.compact.height));

    // The window recipe is the one that fixes a height, so it proves the
    // minimum size is honoured rather than left at the text's own height.
    style_button(*button, theme, palette, buttons.window);
    CHECK(button->GetFont().GetPointSize() == theme.font(*buttons.window.text_role).GetPointSize());
    CHECK(button->GetMinSize().y >= button->FromDIP(buttons.window.height));
    CHECK(button->GetMinSize().x >= button->FromDIP(buttons.window.min_width));

    frame->Destroy();
}

// The design system's Menu/Row: a hovered row and the keyboard's row are the
// same full-width surface.raisedHover band; surface.selected is for things
// that are selected or pressed, not for the row under the pointer. The row draws
// itself into a bitmap, so the colour checked is the one painted.
TEST_CASE("a header menu row is highlighted with the raised hover surface", "[shell][theme][wx]")
{
    const AppWx wx;
    const ShellTheme theme = load_packaged_theme();
    auto* frame = new wxFrame(nullptr, wxID_ANY, "menu row");
    auto* row   = new HeaderButton(frame, theme, HeaderStyle::Menu, "Printer settings", HeaderIcon::None);
    row->SetSize(row->FromDIP(wxSize(280, theme.metrics().menu_row.height)));
    for (const bool dark : {false, true}) {
        const ShellPalette& palette = theme.palette(dark);
        row->set_dark(dark);
        auto fill_at_right_edge = [&] {
            const wxImage image = row->snapshot().ConvertToImage();
            const int x = image.GetWidth() - 3, y = image.GetHeight() / 2;
            return wxColour(image.GetRed(x, y), image.GetGreen(x, y), image.GetBlue(x, y));
        };
        INFO((dark ? "dark" : "light"));
        row->set_menu_selected(false);
        CHECK(fill_at_right_edge() == palette.surface_raised);
        row->set_menu_selected(true);
        CHECK(fill_at_right_edge() == palette.surface_raised_hover);
    }
    frame->Destroy();
}

// The printer half of the header chip while the printer profile came from a
// file: the warning glyph in status.warning takes the printer glyph's place,
// and the words "from the file" make the half wider. Drawn into a bitmap, so
// the colour checked is the one painted.
TEST_CASE("the printer chip marks a printer from the file", "[shell][theme][wx]")
{
    const AppWx wx;
    const ShellTheme theme = load_packaged_theme();
    auto* frame = new wxFrame(nullptr, wxID_ANY, "chip");
    auto* chip  = new PrinterFilamentChip(frame, theme);
    auto close_to = [](const wxColour& a, unsigned char r, unsigned char g, unsigned char b) {
        return std::abs(a.Red() - r) < 24 && std::abs(a.Green() - g) < 24 && std::abs(a.Blue() - b) < 24;
    };
    for (const bool dark : {false, true}) {
        const ShellPalette& palette = theme.palette(dark);
        chip->set_dark(dark);
        INFO((dark ? "dark" : "light"));
        auto glyph_has_warning = [&] {
            HeaderButton& half = chip->printer_half();
            half.SetSize(half.GetBestSize());
            const wxImage image = half.snapshot().ConvertToImage();
            const int glyph_end = half.FromDIP(12 + theme.metrics().button.icon.icon_size);
            for (int x = half.FromDIP(12); x < glyph_end; ++x)
                for (int y = 0; y < image.GetHeight(); ++y)
                    if (close_to(palette.status_warning, image.GetRed(x, y), image.GetGreen(x, y), image.GetBlue(x, y)))
                        return true;
            return false;
        };
        chip->set_printer("Bambu Lab P1S", "0.4", "tooltip", false);
        const int plain_width = chip->printer_half().GetBestSize().x;
        CHECK_FALSE(glyph_has_warning());
        CHECK(chip->printer_half().decoration().detail_more.empty());

        chip->set_printer("Bambu Lab P1S", "0.4", "tooltip", true);
        CHECK(glyph_has_warning());
        CHECK(chip->printer_half().decoration().detail_more == "from the file");
        CHECK(chip->printer_half().GetBestSize().x > plain_width);
    }
    frame->Destroy();
}

// A menu row's second line takes the text role its design names: the printer
// menu's warning line is body-small and its not-connected hint is label, not
// the metadata default. Measured, so a row cannot quietly fall back.
TEST_CASE("a menu row's second line takes the role it is given", "[shell][theme][wx]")
{
    const AppWx wx;
    const ShellTheme theme = load_packaged_theme();
    auto* frame = new wxFrame(nullptr, wxID_ANY, "rows");
    auto width_with = [&](TextRole role) {
        auto* row = new HeaderButton(frame, theme, HeaderStyle::Menu, "P1S", HeaderIcon::None);
        HeaderRowDecoration decoration;
        decoration.sub_label      = "From the file, not one of your printers";
        decoration.sub_label_role = role;
        row->set_decoration(decoration);
        return row->GetBestSize().x;
    };
    const int metadata = width_with(TextRole::Metadata);
    CHECK(width_with(TextRole::Label) > metadata);
    CHECK(width_with(TextRole::BodySmall) > width_with(TextRole::Label));
    frame->Destroy();
}

TEST_CASE("a menu built empty widens to the rows it is given", "[shell][theme][wx]")
{
    const AppWx wx;
    const ShellTheme theme = load_packaged_theme();
    auto* frame = new wxFrame(nullptr, wxID_ANY, "menu");
    // PrinterMenu creates its popup with no rows and fills it afterwards.
    auto* menu = new HeaderMenu(frame, theme, false, {});
    HeaderMenuItem row;
    row.label                     = "Bambu Lab P1S";
    row.decoration.bold           = true;
    row.decoration.sub_label      = wxString::FromUTF8("From the file \xC2\xB7 not one of your printers");
    row.decoration.sub_label_tone = StatusTone::Warning;
    row.decoration.sub_label_role = TextRole::BodySmall;
    menu->replace_items({row});
    auto* button = dynamic_cast<HeaderButton*>(menu->FindWindow("Bambu Lab P1S"));
    REQUIRE(button != nullptr);
    CHECK(button->GetSize().x >= button->GetBestSize().x);
    menu->Destroy();
    frame->Destroy();
}
