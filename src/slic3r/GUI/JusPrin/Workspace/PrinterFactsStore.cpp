#include "PrinterFactsStore.hpp"
#include "UtcTime.hpp"
#include "slic3r/GUI/JusPrin/Support/Files.hpp"
#include "slic3r/GUI/JusPrin/Support/JsonText.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace Slic3r::GUI::JusPrin::Workspace {

namespace {

namespace fs = std::filesystem;
using nlohmann::json;

constexpr int kSchemaVersion = 1;

PrinterFact fact_from(const json& entry)
{
    return {entry.at("printer").get<std::string>(), entry.at("fact").get<std::string>(),
            entry.at("value").get<std::string>(), entry.at("confirmed_at").get<std::string>(),
            entry.at("expires_at").get<std::string>()};
}

json json_from(const PrinterFact& fact)
{
    return json{{"printer", fact.printer},
                {"fact", fact.fact},
                {"value", fact.value},
                {"confirmed_at", fact.confirmed_at},
                {"expires_at", fact.expires_at}};
}

} // namespace

PrinterFactsStore::PrinterFactsStore(Config config) : m_config(std::move(config))
{
    if (m_config.file_path.empty())
        throw std::invalid_argument("PrinterFactsStore requires a file path");
    if (!m_config.now)
        m_config.now = [] { return std::chrono::system_clock::now(); };

    // UTF-8 in, native out: a narrow path on Windows goes through the active
    // code page and cannot spell every profile directory.
    const fs::path  path = fs::u8path(m_config.file_path);
    std::error_code ec;
    if (!fs::exists(path, ec))
        return;

    // A file that cannot be read is ours. It is moved aside, so the next
    // store starts empty, and kept: facts are cheap to state again, but a
    // damaged file is evidence and is not overwritten.
    std::string damage;
    {
        std::ifstream in(path, std::ios::binary);
        if (in.is_open()) {
            std::stringstream buffer;
            buffer << in.rdbuf();
            try {
                const json document = json::parse(buffer.str());
                for (const auto& entry : document.at("facts"))
                    m_facts.push_back(fact_from(entry));
            } catch (const json::exception& error) {
                m_facts.clear();
                damage = error.what();
            }
        } else {
            damage = "it could not be opened";
        }
    }
    if (damage.empty())
        return;
    fs::path aside = path;
    aside += ".corrupt";
    fs::rename(path, aside, ec);
    if (ec)
        damage += "; it could not be moved aside: " + system_message(ec);
    throw std::runtime_error("The printer facts file " + path.u8string() + " could not be read: " + damage);
}

std::vector<PrinterFact> PrinterFactsStore::current(const std::string& printer) const
{
    // ISO 8601 UTC at a fixed width orders the same as the moments it names,
    // so expiry is a string comparison against the same spelling of now.
    const std::string        now = utc_timestamp(m_config.now());
    std::vector<PrinterFact> result;
    for (const PrinterFact& fact : m_facts)
        if (fact.printer == printer && fact.expires_at > now)
            result.push_back(fact);
    std::sort(result.begin(), result.end(),
              [](const PrinterFact& a, const PrinterFact& b) { return a.fact < b.fact; });
    return result;
}

std::vector<PrinterFact> PrinterFactsStore::confirm(const std::string&                   printer,
                                                    const std::vector<FactConfirmation>& confirmations)
{
    const auto        now_point = m_config.now();
    const std::string now       = utc_timestamp(now_point);
    for (const FactConfirmation& confirmation : confirmations) {
        PrinterFact stated{printer, confirmation.fact, confirmation.value, now,
                           utc_timestamp(now_point + confirmation.lifetime)};
        const auto existing = std::find_if(m_facts.begin(), m_facts.end(), [&](const PrinterFact& fact) {
            return fact.printer == printer && fact.fact == confirmation.fact;
        });
        if (existing != m_facts.end())
            *existing = std::move(stated);
        else
            m_facts.push_back(std::move(stated));
    }
    // An expired fact is not true any more; keeping it on disk would only let
    // a later reader mistake it for something the person said recently.
    m_facts.erase(std::remove_if(m_facts.begin(), m_facts.end(),
                                 [&now](const PrinterFact& fact) { return fact.expires_at <= now; }),
                  m_facts.end());
    write();
    return current(printer);
}

void PrinterFactsStore::write()
{
    json document;
    document["version"] = kSchemaVersion;
    document["facts"]   = json::array();
    for (const PrinterFact& fact : m_facts)
        document["facts"].push_back(json_from(fact));

    const fs::path  path = fs::u8path(m_config.file_path);
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    fs::path temp = path;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out.is_open())
            throw std::runtime_error("could not open " + temp.u8string() + " to save printer facts");
        out << json_text(document, 2);
        if (!out.good())
            throw std::runtime_error("could not write " + temp.u8string());
    }
    fs::rename(temp, path, ec);
    if (ec)
        throw std::runtime_error("could not save printer facts to " + m_config.file_path + ": " + system_message(ec));
}

} // namespace Slic3r::GUI::JusPrin::Workspace
