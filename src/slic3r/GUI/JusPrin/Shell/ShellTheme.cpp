#include "ShellTheme.hpp"

#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/Widgets/Label.hpp"

#include <boost/filesystem.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <wx/font.h>

namespace Slic3r::GUI::JusPrin {

namespace {

wxColour parse_color(const nlohmann::json& tokens, const char* group, const char* name)
{
    const nlohmann::json& value = tokens.at(group).at(name);
    wxColour color(wxString::FromUTF8(value.get<std::string>()));
    if (!color.IsOk())
        throw std::runtime_error(std::string("design token ") + group + "." + name + " is not a valid color");
    return color;
}

ShellPalette parse_palette(const nlohmann::json& mode_tokens)
{
    ShellPalette palette;
    palette.surface_canvas          = parse_color(mode_tokens, "surface", "canvas");
    palette.surface_subtle          = parse_color(mode_tokens, "surface", "subtle");
    palette.surface_raised          = parse_color(mode_tokens, "surface", "raised");
    palette.surface_raised_hover = parse_color(mode_tokens, "surface", "raisedHover");
    palette.surface_selected        = parse_color(mode_tokens, "surface", "selected");
    palette.text_primary            = parse_color(mode_tokens, "text", "primary");
    palette.text_secondary          = parse_color(mode_tokens, "text", "secondary");
    palette.border_subtle           = parse_color(mode_tokens, "border", "subtle");
    palette.border_strong           = parse_color(mode_tokens, "border", "strong");
    palette.border_focus            = parse_color(mode_tokens, "border", "focus");
    palette.action_primary          = parse_color(mode_tokens, "action", "primary");
    palette.action_primary_hover    = parse_color(mode_tokens, "action", "primaryHover");
    palette.action_primary_pressed  = parse_color(mode_tokens, "action", "primaryPressed");
    palette.action_primary_text     = parse_color(mode_tokens, "action", "primaryText");
    palette.action_disabled         = parse_color(mode_tokens, "action", "disabled");
    palette.action_disabled_text    = parse_color(mode_tokens, "action", "disabledText");
    palette.status_warning          = parse_color(mode_tokens, "status", "warning");
    palette.status_success          = parse_color(mode_tokens, "status", "success");
    palette.status_success_on_action = parse_color(mode_tokens, "status", "successOnAction");
    palette.status_danger           = parse_color(mode_tokens, "status", "danger");
    palette.overlay_scrim            = parse_color(mode_tokens, "overlay", "scrim");
    palette.axis_x                   = parse_color(mode_tokens, "axis", "x");
    palette.axis_y                   = parse_color(mode_tokens, "axis", "y");
    palette.axis_z                   = parse_color(mode_tokens, "axis", "z");
    return palette;
}

// A DIP value or a font weight: the token file promises whole numbers, so
// anything else is a malformed file rather than something to round.
int parse_int(const nlohmann::json& group, const std::string& path, const char* name)
{
    const nlohmann::json& value = group.at(name);
    if (!value.is_number_integer())
        throw std::runtime_error("design token " + path + "." + name + " is not a whole number");
    return value.get<int>();
}

// An elevation tier's colour for one mode: its color with that mode's opacity as alpha.
wxColour parse_shadow_color(const nlohmann::json& tokens, const char* tier, const char* mode)
{
    const std::string path = std::string("elevation.") + tier;
    const nlohmann::json& elevation = tokens.at("elevation").at(tier);
    wxColour color(wxString::FromUTF8(elevation.at("color").get<std::string>()));
    if (!color.IsOk())
        throw std::runtime_error("design token " + path + ".color is not a valid color");
    const nlohmann::json& opacity = elevation.at("opacity").at(mode);
    if (!opacity.is_number() || opacity.get<double>() < 0.0 || opacity.get<double>() > 1.0)
        throw std::runtime_error("design token " + path + ".opacity." + mode + " is not between 0 and 1");
    return wxColour(color.Red(), color.Green(), color.Blue(), wxColour::ChannelType(std::lround(opacity.get<double>() * 255.0)));
}

ElevationMetrics parse_elevation(const nlohmann::json& tokens, const char* tier)
{
    const std::string path = std::string("elevation.") + tier;
    const nlohmann::json& elevation = tokens.at("elevation").at(tier);
    ElevationMetrics e;
    e.offset_x = parse_int(elevation, path, "offsetX");
    e.offset_y = parse_int(elevation, path, "offsetY");
    e.blur     = parse_int(elevation, path, "blur");
    e.spread   = parse_int(elevation, path, "spread");
    return e;
}

TextRole parse_text_role(const nlohmann::json& recipe, const std::string& path, const char* key = "textRole")
{
    const std::string name = recipe.at(key).get<std::string>();
    if (name == "pageTitle")     return TextRole::PageTitle;
    if (name == "section")       return TextRole::Section;
    if (name == "body")          return TextRole::Body;
    if (name == "bodyBold")      return TextRole::BodyBold;
    if (name == "bodySmall")     return TextRole::BodySmall;
    if (name == "bodySmallBold") return TextRole::BodySmallBold;
    if (name == "label")         return TextRole::Label;
    if (name == "labelBold")     return TextRole::LabelBold;
    if (name == "metadata")      return TextRole::Metadata;
    if (name == "metadataBold")  return TextRole::MetadataBold;
    throw std::runtime_error("design token " + path + "." + key + " names an unknown role: " + name);
}

TypeStyle parse_type_style(const nlohmann::json& roles, const char* name)
{
    const std::string path = std::string("typography.roles.") + name;
    const nlohmann::json& role = roles.at(name);
    TypeStyle style;
    style.size        = parse_int(role, path, "size");
    style.line_height = parse_int(role, path, "lineHeight");
    style.weight      = parse_int(role, path, "weight");
    if (style.weight != 400 && style.weight != 700)
        throw std::runtime_error("design token " + path + ".weight must be 400 or 700");
    return style;
}

ButtonMetrics parse_buttons(const nlohmann::json& buttons)
{
    ButtonMetrics b;
    // Each recipe reads exactly the fields the token file gives it, so a
    // recipe that loses a field fails loudly instead of measuring as 0.
    const nlohmann::json& compact = buttons.at("compact");
    b.compact.padding_x = parse_int(compact, "component.button.compact", "paddingX");
    b.compact.padding_y = parse_int(compact, "component.button.compact", "paddingY");
    b.compact.radius    = parse_int(compact, "component.button.compact", "radius");
    b.compact.text_role = parse_text_role(compact, "component.button.compact");

    const nlohmann::json& window = buttons.at("window");
    b.window.min_width = parse_int(window, "component.button.window", "minWidth");
    b.window.height    = parse_int(window, "component.button.window", "height");
    b.window.radius    = parse_int(window, "component.button.window", "radius");
    b.window.text_role = parse_text_role(window, "component.button.window");

    const nlohmann::json& choice = buttons.at("choice");
    b.choice.min_width = parse_int(choice, "component.button.choice", "minWidth");
    b.choice.height    = parse_int(choice, "component.button.choice", "height");
    b.choice.padding_x = parse_int(choice, "component.button.choice", "paddingX");
    b.choice.padding_y = parse_int(choice, "component.button.choice", "paddingY");
    b.choice.radius    = parse_int(choice, "component.button.choice", "radius");
    b.choice.text_role = parse_text_role(choice, "component.button.choice");

    const nlohmann::json& parameter = buttons.at("parameter");
    b.parameter.width     = parse_int(parameter, "component.button.parameter", "width");
    b.parameter.height    = parse_int(parameter, "component.button.parameter", "height");
    b.parameter.radius    = parse_int(parameter, "component.button.parameter", "radius");
    b.parameter.text_role = parse_text_role(parameter, "component.button.parameter");

    const nlohmann::json& icon = buttons.at("icon");
    b.icon.width     = parse_int(icon, "component.button.icon", "width");
    b.icon.height    = parse_int(icon, "component.button.icon", "height");
    b.icon.icon_size = parse_int(icon, "component.button.icon", "iconSize");
    b.icon.radius    = parse_int(icon, "component.button.icon", "radius");

    const nlohmann::json& icon_compact = buttons.at("iconCompact");
    b.icon_compact.width     = parse_int(icon_compact, "component.button.iconCompact", "width");
    b.icon_compact.height    = parse_int(icon_compact, "component.button.iconCompact", "height");
    b.icon_compact.icon_size = parse_int(icon_compact, "component.button.iconCompact", "iconSize");
    b.icon_compact.radius    = parse_int(icon_compact, "component.button.iconCompact", "radius");

    const nlohmann::json& expanded = buttons.at("expanded");
    b.expanded.min_height = parse_int(expanded, "component.button.expanded", "minHeight");
    b.expanded.padding_x  = parse_int(expanded, "component.button.expanded", "paddingX");
    b.expanded.padding_y  = parse_int(expanded, "component.button.expanded", "paddingY");
    b.expanded.radius     = parse_int(expanded, "component.button.expanded", "radius");
    b.expanded.text_role  = parse_text_role(expanded, "component.button.expanded");

    const nlohmann::json& secondary = buttons.at("secondary");
    b.secondary.padding_x = parse_int(secondary, "component.button.secondary", "paddingX");
    b.secondary.padding_y = parse_int(secondary, "component.button.secondary", "paddingY");
    b.secondary.radius = parse_int(secondary, "component.button.secondary", "radius");
    b.secondary.text_role = parse_text_role(secondary, "component.button.secondary");

    const nlohmann::json& secondary_small = buttons.at("secondarySmall");
    b.secondary_small.height    = parse_int(secondary_small, "component.button.secondarySmall", "height");
    b.secondary_small.padding_x = parse_int(secondary_small, "component.button.secondarySmall", "paddingX");
    b.secondary_small.padding_y = parse_int(secondary_small, "component.button.secondarySmall", "paddingY");
    b.secondary_small.radius    = parse_int(secondary_small, "component.button.secondarySmall", "radius");
    b.secondary_small.text_role = parse_text_role(secondary_small, "component.button.secondarySmall");

    const nlohmann::json& link = buttons.at("link");
    b.link.height    = parse_int(link, "component.button.link", "height");
    b.link.padding_x = parse_int(link, "component.button.link", "paddingX");
    b.link.padding_y = parse_int(link, "component.button.link", "paddingY");
    b.link.radius    = parse_int(link, "component.button.link", "radius");
    b.link.text_role = parse_text_role(link, "component.button.link");

    const nlohmann::json& primary = buttons.at("primary");
    b.primary.padding_x  = parse_int(primary, "component.button.primary", "paddingX");
    b.primary.padding_y  = parse_int(primary, "component.button.primary", "paddingY");
    b.primary.radius     = parse_int(primary, "component.button.primary", "radius");
    b.primary.text_role  = parse_text_role(primary, "component.button.primary");
    return b;
}

ShellMetrics parse_metrics(const nlohmann::json& tokens)
{
    ShellMetrics m;
    const nlohmann::json& radius = tokens.at("dimension").at("radius");
    m.radius_small  = parse_int(radius, "dimension.radius", "small");
    m.radius_medium = parse_int(radius, "dimension.radius", "medium");
    m.radius_large  = parse_int(radius, "dimension.radius", "large");
    m.radius_chip   = parse_int(radius, "dimension.radius", "chip");
    m.radius_full   = parse_int(radius, "dimension.radius", "full");

    const nlohmann::json& space = tokens.at("dimension").at("space");
    m.space_half = parse_int(space, "dimension.space", "0.5");
    m.space_1  = parse_int(space, "dimension.space", "1");
    m.space_2  = parse_int(space, "dimension.space", "2");
    m.space_3  = parse_int(space, "dimension.space", "3");
    m.space_4  = parse_int(space, "dimension.space", "4");
    m.space_5  = parse_int(space, "dimension.space", "5");
    m.space_6  = parse_int(space, "dimension.space", "6");
    m.space_8  = parse_int(space, "dimension.space", "8");
    m.space_10 = parse_int(space, "dimension.space", "10");
    m.space_12 = parse_int(space, "dimension.space", "12");

    m.elevation_medium = parse_elevation(tokens, "medium");

    const nlohmann::json& component = tokens.at("component");
    m.button = parse_buttons(component.at("button"));

    const nlohmann::json& field = component.at("field");
    m.field.height         = parse_int(field, "component.field", "height");
    m.field.radius         = parse_int(field, "component.field", "radius");
    m.field.padding_x      = parse_int(field, "component.field", "paddingX");
    m.field.min_width      = parse_int(field, "component.field", "minWidth");
    m.field.text_role      = parse_text_role(field, "component.field");
    m.field.unit_text_role = parse_text_role(field, "component.field", "unitTextRole");

    const nlohmann::json& select = component.at("select");
    m.select.height       = parse_int(select, "component.select", "height");
    m.select.radius       = parse_int(select, "component.select", "radius");
    m.select.padding_x    = parse_int(select, "component.select", "paddingX");
    m.select.chevron_size = parse_int(select, "component.select", "chevronSize");
    m.select.text_role    = parse_text_role(select, "component.select");

    const nlohmann::json& checkbox = component.at("checkbox");
    m.checkbox.size       = parse_int(checkbox, "component.checkbox", "size");
    m.checkbox.radius     = parse_int(checkbox, "component.checkbox", "radius");
    m.checkbox.glyph_size = parse_int(checkbox, "component.checkbox", "glyphSize");
    m.checkbox.label_gap  = parse_int(checkbox, "component.checkbox", "labelGap");
    m.checkbox.text_role  = parse_text_role(checkbox, "component.checkbox");
    m.status_dot.size     = parse_int(component.at("statusDot"), "component.statusDot", "size");
    m.dashed_ring.dash    = parse_int(component.at("dashedRing"), "component.dashedRing", "dash");
    m.dashed_ring.gap     = parse_int(component.at("dashedRing"), "component.dashedRing", "gap");
    m.group_header.height = parse_int(component.at("groupHeader"), "component.groupHeader", "height");

    const nlohmann::json& form_row = component.at("formRow");
    m.form_row.height      = parse_int(form_row, "component.formRow", "height");
    m.form_row.gap         = parse_int(form_row, "component.formRow", "gap");
    m.form_row.label_width = parse_int(form_row, "component.formRow", "labelWidth");
    m.form_row.text_role   = parse_text_role(form_row, "component.formRow");

    const nlohmann::json& tool_panel = component.at("toolPanel");
    m.tool_panel.padding         = parse_int(tool_panel, "component.toolPanel", "padding");
    m.tool_panel.row_gap         = parse_int(tool_panel, "component.toolPanel", "rowGap");
    m.tool_panel.radius          = parse_int(tool_panel, "component.toolPanel", "radius");
    m.tool_panel.min_width       = parse_int(tool_panel, "component.toolPanel", "minWidth");
    m.tool_panel.title_text_role = parse_text_role(tool_panel, "component.toolPanel", "titleTextRole");

    const nlohmann::json& print_issues = component.at("printIssues");
    m.print_issues.bubble_width = parse_int(print_issues, "component.printIssues", "bubbleWidth");
    m.print_issues.list_width   = parse_int(print_issues, "component.printIssues", "listWidth");

    const nlohmann::json& chip = component.at("chip");
    m.chip.height = parse_int(chip, "component.chip", "height");
    m.chip.radius = parse_int(chip, "component.chip", "radius");

    const nlohmann::json& menu_row = component.at("menuRow");
    m.menu_row.height = parse_int(menu_row, "component.menuRow", "height");
    m.menu_row.radius = parse_int(menu_row, "component.menuRow", "radius");
    m.menu_row.side_inset = parse_int(menu_row, "component.menuRow", "sideInset");

    const nlohmann::json& popover = component.at("popover");
    m.popover.padding_y = parse_int(popover, "component.popover", "paddingY");
    m.popover.row_gap   = parse_int(popover, "component.popover", "rowGap");
    m.popover.radius    = parse_int(popover, "component.popover", "radius");
    m.popover.border_width = parse_int(popover, "component.popover", "borderWidth");
    m.popover.width        = parse_int(popover, "component.popover", "width");

    m.status_row.height = parse_int(component.at("statusRow"), "component.statusRow", "height");

    const nlohmann::json& agent_pane = component.at("agentPane");
    m.agent_pane.width                    = parse_int(agent_pane, "component.agentPane", "width");
    m.agent_pane.min_width                = parse_int(agent_pane, "component.agentPane", "minWidth");
    m.agent_pane.workspace_min_width      = parse_int(agent_pane, "component.agentPane", "workspaceMinWidth");
    m.agent_pane.resize_handle_width      = parse_int(agent_pane, "component.agentPane", "resizeHandleWidth");
    m.agent_pane.resize_handle_line_width = parse_int(agent_pane, "component.agentPane", "resizeHandleLineWidth");

    const nlohmann::json& left_pane = component.at("leftPane");
    const auto            pane_int  = [&left_pane](const char* key) { return parse_int(left_pane, "component.leftPane", key); };
    m.left_pane.width                    = pane_int("width");
    m.left_pane.min_width                = pane_int("minWidth");
    m.left_pane.padding_y                = pane_int("paddingY");
    m.left_pane.tab_height               = pane_int("tabHeight");
    m.left_pane.tab_indicator_height     = pane_int("tabIndicatorHeight");
    m.left_pane.list_padding_y           = pane_int("listPaddingY");
    m.left_pane.row_gap                  = pane_int("rowGap");
    m.left_pane.row_padding_x            = pane_int("rowPaddingX");
    m.left_pane.row_padding_y            = pane_int("rowPaddingY");
    m.left_pane.plate_row_height         = pane_int("plateRowHeight");
    m.left_pane.object_row_height        = pane_int("objectRowHeight");
    m.left_pane.object_indent            = pane_int("objectIndent");
    m.left_pane.glyph_size               = pane_int("glyphSize");
    m.left_pane.plate_gap                = pane_int("plateGap");
    m.left_pane.object_gap               = pane_int("objectGap");
    m.left_pane.summary_indent           = pane_int("summaryIndent");
    m.left_pane.summary_padding_bottom   = pane_int("summaryPaddingBottom");
    m.left_pane.add_plate_padding_top    = pane_int("addPlatePaddingTop");
    m.left_pane.add_plate_padding_bottom = pane_int("addPlatePaddingBottom");
    m.left_pane.add_plate_padding_x      = pane_int("addPlatePaddingX");
    m.left_pane.add_plate_button_height  = pane_int("addPlateButtonHeight");

    const nlohmann::json& swatch = component.at("swatch");
    m.swatch.size               = parse_int(swatch, "component.swatch", "size");
    m.swatch.radius             = parse_int(swatch, "component.swatch", "radius");
    m.swatch.gap                = parse_int(swatch, "component.swatch", "gap");
    m.swatch.caption_gap        = parse_int(swatch, "component.swatch", "captionGap");
    m.swatch.inset              = parse_int(swatch, "component.swatch", "inset");
    m.swatch.current_inset      = parse_int(swatch, "component.swatch", "currentInset");
    m.swatch.ring_width         = parse_int(swatch, "component.swatch", "ringWidth");
    m.swatch.current_ring_width = parse_int(swatch, "component.swatch", "currentRingWidth");
    m.swatch.glyph_width        = parse_int(swatch, "component.swatch", "glyphWidth");

    const nlohmann::json& slot_dot = component.at("slotDot");
    m.slot_dot.size         = parse_int(slot_dot, "component.slotDot", "size");
    m.slot_dot.compact_size = parse_int(slot_dot, "component.slotDot", "compactSize");
    m.slot_dot.gap          = parse_int(slot_dot, "component.slotDot", "gap");
    m.slot_dot.compact_gap  = parse_int(slot_dot, "component.slotDot", "compactGap");
    m.slot_dot.label_gap    = parse_int(slot_dot, "component.slotDot", "labelGap");
    m.slot_dot.faded_alpha  = parse_int(slot_dot, "component.slotDot", "fadedAlpha");

    const nlohmann::json& focus = component.at("focus");
    m.focus.width  = parse_int(focus, "component.focus", "width");
    m.focus.offset = parse_int(focus, "component.focus", "offset");

    const nlohmann::json& printer_card = component.at("printerCard");
    m.printer_card.column_width = parse_int(printer_card, "component.printerCard", "columnWidth");
    m.printer_card.radius       = parse_int(printer_card, "component.printerCard", "radius");

    const nlohmann::json& preferences = component.at("preferences");
    m.preferences.width  = parse_int(preferences, "component.preferences", "width");
    m.preferences.height = parse_int(preferences, "component.preferences", "height");

    const nlohmann::json& orca_import = component.at("orcaImport");
    m.orca_import.width  = parse_int(orca_import, "component.orcaImport", "width");
    m.orca_import.height = parse_int(orca_import, "component.orcaImport", "height");
    const nlohmann::json& guide = component.at("guide");
    m.guide.width  = parse_int(guide, "component.guide", "width");
    m.guide.height = parse_int(guide, "component.guide", "height");

    const nlohmann::json& splash = component.at("splash");
    m.splash.size              = parse_int(splash, "component.splash", "size");
    m.splash.version_top       = parse_int(splash, "component.splash", "versionTop");
    m.splash.name_left         = parse_int(splash, "component.splash", "nameLeft");
    m.splash.name_top          = parse_int(splash, "component.splash", "nameTop");
    m.splash.name_width        = parse_int(splash, "component.splash", "nameWidth");
    m.splash.name_height       = parse_int(splash, "component.splash", "nameHeight");

    const nlohmann::json& about = component.at("about");
    m.about.width            = parse_int(about, "component.about", "width");
    m.about.lockup_height    = parse_int(about, "component.about", "lockupHeight");
    m.about.name_left        = parse_int(about, "component.about", "nameLeft");
    m.about.name_top         = parse_int(about, "component.about", "nameTop");
    m.about.name_width       = parse_int(about, "component.about", "nameWidth");
    m.about.name_height      = parse_int(about, "component.about", "nameHeight");
    m.about.help_label_width = parse_int(about, "component.about", "helpLabelWidth");
    m.about.copied_ms        = parse_int(about, "component.about", "copiedMs");
    return m;
}

} // namespace

ShellTheme ShellTheme::load_from_resources()
{
    const boost::filesystem::path path = boost::filesystem::path(resources_dir()) / "jusprin" / "ui" / "design-tokens.json";
    std::ifstream file(std::filesystem::u8path(path.string()));
    if (!file.is_open())
        throw std::runtime_error("design token file is missing: " + path.string());

    try {
        const nlohmann::json tokens = nlohmann::json::parse(file);
        ShellTheme theme;
        theme.m_light   = parse_palette(tokens.at("semantic").at("light"));
        theme.m_dark    = parse_palette(tokens.at("semantic").at("dark"));
        theme.m_light.elevation_subtle = parse_shadow_color(tokens, "subtle", "light");
        theme.m_dark.elevation_subtle  = parse_shadow_color(tokens, "subtle", "dark");
        theme.m_light.elevation_medium = parse_shadow_color(tokens, "medium", "light");
        theme.m_dark.elevation_medium  = parse_shadow_color(tokens, "medium", "dark");
        theme.m_metrics = parse_metrics(tokens);

        const nlohmann::json& roles = tokens.at("typography").at("roles");
        theme.m_type_styles[size_t(TextRole::PageTitle)]     = parse_type_style(roles, "pageTitle");
        theme.m_type_styles[size_t(TextRole::Section)]       = parse_type_style(roles, "section");
        theme.m_type_styles[size_t(TextRole::Body)]          = parse_type_style(roles, "body");
        theme.m_type_styles[size_t(TextRole::BodyBold)]      = parse_type_style(roles, "bodyBold");
        theme.m_type_styles[size_t(TextRole::BodySmall)]     = parse_type_style(roles, "bodySmall");
        theme.m_type_styles[size_t(TextRole::BodySmallBold)] = parse_type_style(roles, "bodySmallBold");
        theme.m_type_styles[size_t(TextRole::Label)]         = parse_type_style(roles, "label");
        theme.m_type_styles[size_t(TextRole::LabelBold)]     = parse_type_style(roles, "labelBold");
        theme.m_type_styles[size_t(TextRole::Metadata)]      = parse_type_style(roles, "metadata");
        theme.m_type_styles[size_t(TextRole::MetadataBold)]  = parse_type_style(roles, "metadataBold");
        // typography.code sits beside the roles, with the same three numbers.
        theme.m_code_style = parse_type_style(tokens.at("typography"), "code");
        return theme;
    } catch (const nlohmann::json::exception& error) {
        throw std::runtime_error(std::string("design token file could not be parsed: ") + error.what());
    }
}

const wxFont& ShellTheme::font(TextRole role) const
{
    wxFont& font = m_fonts[size_t(role)];
    if (font.IsOk())
        return font;
    const TypeStyle& style = type_style(role);
    font = Label::sysFont(style.size, style.weight == 700);
#ifndef __APPLE__
    // The role sizes are DIP. A point is a DIP on macOS, so sysFont renders
    // the token exactly there; elsewhere wx resolves points at 96 dpi and
    // sysFont's integer 4/5 truncation lands 14 on 15 px and 10 on 11 px.
    // Restating the size as exact points keeps the face and weight sysFont
    // chose and makes the em `size` px at 96 dpi, scaled by the window DPI.
    font.SetFractionalPointSize(style.size * 72.0 / 96.0);
#endif
    return font;
}

const wxFont& ShellTheme::code_font() const
{
    if (m_code_font.IsOk())
        return m_code_font;
    m_code_font = wxFont(wxFontInfo().Family(wxFONTFAMILY_TELETYPE));
    // As font(): the role's size is DIP, which is a point only on macOS.
#ifdef __APPLE__
    m_code_font.SetPointSize(m_code_style.size);
#else
    m_code_font.SetFractionalPointSize(m_code_style.size * 72.0 / 96.0);
#endif
    m_code_font.SetWeight(m_code_style.weight == 700 ? wxFONTWEIGHT_BOLD : wxFONTWEIGHT_NORMAL);
    return m_code_font;
}

} // namespace Slic3r::GUI::JusPrin
