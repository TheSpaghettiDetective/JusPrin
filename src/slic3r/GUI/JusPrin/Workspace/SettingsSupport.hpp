#pragma once

#include "Workspace.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <cctype>
#include <locale>
#include <numeric>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace Slic3r::GUI::JusPrin::Workspace {

// The settings no tool changes, in any scope. Every other setting a scope
// holds is writable: OrcaSettings refuses, for any key, the values that
// would make Orca ask or that it would not print, and apply reports whatever
// Orca rewrote. A key belongs here for what a wrong value does outside the
// print, not because nobody has needed it yet. The printer's hardware and a
// preset's identity and compatibility were here until 2026-11-21.
inline bool blocked_setting(const std::string& key)
{
    constexpr std::string_view keys[] = {
        // Runs a program on this computer when G-code is exported.
        "post_process",
        // Where a printer is on the network, and how to sign in to it.
        "host_type", "print_host", "print_host_webui", "printhost_port", "printhost_apikey", "printhost_user",
        "printhost_password", "printhost_authorization_type", "printhost_cafile", "printhost_ssl_ignore_revoke",
        "bbl_use_printhost", "printer_agent", "flashforge_serial_number"};
    return std::find(std::begin(keys), std::end(keys), key) != std::end(keys);
}

// The caller checks that the key is one its scope holds.
inline bool writable_setting(const std::string& key) { return !blocked_setting(key); }

// The printer keys whose values no tool returns: where a print host is and the
// credentials for it. A tool result goes to a model provider and into the
// saved conversation. These are the keys OrcaSlicer itself keeps out of
// everything that leaves the machine -- G-code (banned_keys in GCode.cpp),
// project files (PresetBundle::full_config_secure) and exported presets
// (ExportPresetBundleDialog) -- and the addresses are among them because a
// host URL may carry "user:password@". Search still lists the settings, which
// tells a caller they exist and holds no value. None of them may be writable.
inline constexpr std::string_view kWithheldSettings[] = {"print_host", "print_host_webui", "printhost_apikey", "printhost_cafile",
                                                         "printhost_user", "printhost_password", "printhost_port"};

inline bool withheld_setting(const std::string& key)
{
    return std::find(std::begin(kWithheldSettings), std::end(kWithheldSettings), key) != std::end(kWithheldSettings);
}

inline SettingIssue withheld_setting_issue(const std::string& key)
{
    return {key, "withheld_setting", "This holds a printer's connection address or credentials, which the tools never return. "
                                     "The person sees and changes it in the printer's connection settings."};
}

inline const char* scope_name(SettingsScope scope)
{
    switch (scope) {
    case SettingsScope::Process: return "process";
    case SettingsScope::Object: return "object";
    case SettingsScope::Filament: return "filament";
    case SettingsScope::Printer: return "printer";
    }
    return "process";
}

// Case-folded for a substring search over ASCII keys and labels. Not a
// locale-aware fold: Orca's setting keys are ASCII, and a preset name that is
// not still matches on the part that is.
inline std::string ascii_lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) { return std::tolower(ch); });
    return text;
}

// `changed` lists the keys whose value differs from the saved preset; only
// read when the query asks for changed settings.
inline SettingsSearchResult search_setting_definitions(const std::vector<SettingDefinition>& definitions,
                                                       const SettingsQuery& query,
                                                       const std::vector<std::string>& changed = {})
{
    SettingsSearchResult result;
    std::size_t offset = 0;
    if (query.limit == 0 || query.limit > 25) {
        result.error = SettingIssue{"", "invalid_arguments", "Search limit must be between 1 and 25."};
        return result;
    }
    if (!query.cursor.empty()) {
        const std::string_view cursor(query.cursor);
        const auto digits = cursor.substr(std::min<std::size_t>(7, cursor.size()));
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), offset);
        if (cursor.substr(0, 7) != "offset:" || digits.empty() || parsed.ec != std::errc() ||
            parsed.ptr != digits.data() + digits.size()) {
            result.error = SettingIssue{"", "invalid_arguments", "Invalid settings cursor. Search again without a cursor."};
            return result;
        }
    }
    // Several words or keys search for each of them; a setting that matches
    // more of them ranks first, then by how well its best term matched.
    std::vector<std::string> terms;
    const std::string text = ascii_lower(query.text);
    for (std::size_t start = 0; start <= text.size();) {
        const std::size_t end = std::min(text.find_first_of(" ,;", start), text.size());
        if (end > start)
            terms.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    if (terms.empty())
        terms.push_back({});
    std::vector<std::pair<std::size_t, const SettingDefinition*>> matches;
    for (const auto& def : definitions) {
        if (query.writable_only && !def.writable)
            continue;
        if (query.changed_only && std::find(changed.begin(), changed.end(), def.key) == changed.end())
            continue;
        const std::string key = ascii_lower(def.key), label = ascii_lower(def.label), description = ascii_lower(def.description);
        std::size_t matched = 0, best = 4;
        for (const std::string& term : terms) {
            // A key that holds the term ranks with the keys that start with it:
            // "support" finds enable_support among the support_ keys.
            const std::size_t rank = key == term ? 0 : key.find(term) != std::string::npos ? 1 : label.find(term) != std::string::npos ? 2 :
                                     description.find(term) != std::string::npos ? 3 : 4;
            if (rank < 4) {
                ++matched;
                best = std::min(best, rank);
            }
        }
        if (matched > 0)
            matches.emplace_back((terms.size() - matched) * 4 + best, &def);
    }
    std::sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
        return a.first < b.first || (a.first == b.first && a.second->key < b.second->key);
    });
    if (offset > matches.size()) {
        result.error = SettingIssue{"", "invalid_arguments", "Settings cursor is past the last match. Search again."};
        return result;
    }
    const std::size_t end = offset + std::min(query.limit, matches.size() - offset);
    for (std::size_t i = offset; i < end; ++i)
        result.items.push_back(*matches[i].second);
    result.truncated = end < matches.size();
    if (result.truncated)
        result.next_cursor = "offset:" + std::to_string(end);
    return result;
}

inline std::vector<std::string> setting_words(const std::string& key)
{
    std::vector<std::string> words;
    std::size_t start = 0;
    for (std::size_t end; (end = key.find('_', start)) != std::string::npos; start = end + 1)
        words.push_back(key.substr(start, end - start));
    words.push_back(key.substr(start));
    return words;
}

inline std::vector<std::string> setting_suggestions(const std::string& key,
                                                    const std::vector<SettingDefinition>& definitions)
{
    // Edit distance handles misspellings, and shared words handle guessed
    // names ("enable_brim" for "brim_type"), without a second alias catalog.
    // More shared words first, writable settings before read-only ones, then
    // the closer spelling.
    using Rank = std::tuple<std::size_t, bool, std::size_t, std::string>;
    std::vector<Rank> ranked;
    const std::string needle = ascii_lower(key);
    const auto words = setting_words(needle);
    for (const auto& def : definitions) {
        std::vector<std::size_t> row(def.key.size() + 1);
        std::iota(row.begin(), row.end(), 0);
        for (std::size_t i = 0; i < needle.size(); ++i) {
            std::size_t diagonal = row[0];
            row[0] = i + 1;
            for (std::size_t j = 0; j < def.key.size(); ++j) {
                const auto old = row[j + 1];
                row[j + 1] = std::min({row[j] + 1, old + 1, diagonal + (needle[i] != def.key[j])});
                diagonal = old;
            }
        }
        // "enable" alone says nothing about which setting was meant; with a
        // word that does ("support_enable"), it counts.
        std::size_t shared = 0;
        bool        telling = false;
        for (const auto& word : words)
            if (word.size() >= 4 && ("_" + def.key + "_").find("_" + word + "_") != std::string::npos) {
                ++shared;
                telling = telling || word != "enable";
            }
        if (!telling)
            shared = 0;
        if (shared > 0 || row.back() <= std::max<std::size_t>(2, needle.size() / 3))
            ranked.emplace_back(std::numeric_limits<std::size_t>::max() - shared, !def.writable, row.back(), def.key);
    }
    std::sort(ranked.begin(), ranked.end());
    std::vector<std::string> result;
    for (std::size_t i = 0; i < std::min<std::size_t>(3, ranked.size()); ++i)
        result.push_back(std::get<3>(ranked[i]));
    return result;
}

inline std::vector<SettingChange> previewed_changes(const SettingsPreview& preview)
{
    auto result = preview.changes;
    result.insert(result.end(), preview.dependencies.begin(), preview.dependencies.end());
    return result;
}

// The setting an apply found at another value than its preview read. `now` is
// nothing when the preset no longer holds the setting.
inline std::string previewed_setting_changed(const SettingChange& previewed, const std::optional<std::string>& now)
{
    return previewed.key + " was " + previewed.before + " when it was previewed and " + (now ? "is " + *now + " now" : "is gone now") +
           ". Read and preview again.";
}

// How the changes a patch would make now differ from the ones its preview
// showed, by the first setting that does. Nothing when they are the same.
inline std::optional<std::string> preview_mismatch(const std::vector<SettingChange>& previewed, const std::vector<SettingChange>& now)
{
    const auto words = [](const std::vector<SettingChange>& changes, std::size_t index) {
        return index < changes.size() ? "changes " + changes[index].key + " from " + changes[index].before + " to " + changes[index].after :
                                        std::string("changes nothing more");
    };
    for (std::size_t index = 0; index < std::max(previewed.size(), now.size()); ++index)
        if (index >= previewed.size() || index >= now.size() || previewed[index].key != now[index].key ||
            previewed[index].before != now[index].before || previewed[index].after != now[index].after)
            return "The patch no longer matches its preview: it now " + words(now, index) + ", and the preview said it " +
                   words(previewed, index) + ". Preview again.";
    return std::nullopt;
}

// The values a setting takes, as a sentence to follow a refused one; empty
// when it has no limits.
inline std::string setting_limits(const SettingDefinition& definition)
{
    if (!definition.enum_values.empty()) {
        std::string values;
        for (const std::string& value : definition.enum_values)
            values += (values.empty() ? "" : ", ") + value;
        return " It takes one of: " + values + ".";
    }
    const auto number = [](double value) {
        std::ostringstream text;
        text.imbue(std::locale::classic());
        text << value;
        return text.str();
    };
    if (definition.min && definition.max)
        return " It takes " + number(*definition.min) + " to " + number(*definition.max) + ".";
    if (definition.min)
        return " It takes " + number(*definition.min) + " or more.";
    if (definition.max)
        return " It takes " + number(*definition.max) + " or less.";
    return {};
}

} // namespace Slic3r::GUI::JusPrin::Workspace
