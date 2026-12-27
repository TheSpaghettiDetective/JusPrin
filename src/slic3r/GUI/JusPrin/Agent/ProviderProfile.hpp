#pragma once

// A model provider as data: which API family it speaks, where, how it is
// authenticated, which model it is given by default, what it is called in
// the errors shown to the person, and any fixed headers it wants. The turn
// loop (ProviderAgent) and the codecs read it; the table below is the only
// place a provider's name decides anything.

#include "AgentTransport.hpp"
#include "slic3r/GUI/JusPrin/Updates/Version.hpp"

#include <cstddef>
#include <optional>
#include <regex>
#include <stdexcept>
#include <string>
#include <vector>

namespace Slic3r::GUI::JusPrin::Agent {

// The wire format a provider speaks; one codec per family.
enum class ProviderFamily { Responses, Anthropic };

// How the API key travels: `Authorization: Bearer <key>`, or `x-api-key: <key>`.
// None sends no credential: a model on this computer needs none.
enum class AuthStyle { Bearer, ApiKeyHeader, None };

struct ProviderProfile
{
    std::string    id;
    ProviderFamily family{ProviderFamily::Responses};
    std::string    endpoint;
    AuthStyle      auth{AuthStyle::Bearer};
    // The provider's default; a configured model replaces it in the copy the
    // agent is built with.
    std::string    model;
    // In the error text, as in "The OpenAI API key was rejected".
    std::string    display_name;
    // Sent on every request, after the credential.
    std::vector<AgentHttpHeader> headers;
    // The most output tokens one response may use, for a family that
    // requires the number (Anthropic), and for a model on this computer the
    // limit the person set, sent as max_output_tokens; 0 where none is sent.
    // The app never picks one for a model on this computer: the app that
    // runs it, or the gateway in front of it, applies its own.
    unsigned       max_tokens{0};
    // How hard the model thinks before a reply, chosen per chat: one of the
    // levels the provider's model list offers for this model ("low",
    // "medium", "high", ...). Empty sends nothing, so the model's own default
    // applies. Title requests never carry it.
    std::string    effort;
    // The credential is a JusPrin account's sign-in rather than an API key,
    // and the endpoint is JusPrin's gateway. Every request names its turn
    // (X-JusPrin-Turn) and says whether it is a title (X-JusPrin-Request),
    // because the gateway charges the account once per turn and never for a
    // title; a refusal means the sign-in has ended, and 402 means the
    // account's allowance is used up. A reply also names its chat
    // (X-JusPrin-Chat), so the gateway can keep the chat whole.
    bool           account_sign_in{false};
    // The provider's own web search, as the Responses API tools list names
    // it: OpenAI's spelling, which JusPrin's gateway passes to OpenAI, unless
    // the row gives its own. The Messages API has one spelling, which
    // AnthropicCodec writes.
    std::string    web_search_type{"web_search"};
    // A model the person runs on this computer with an app such as Ollama
    // or LM Studio, at an address they entered (local_endpoint()). It needs
    // no key and no cloud consent: nothing leaves the computer.
    bool           on_this_computer{false};
    // The Messages API family only: the size of request, in input tokens, at
    // which the provider summarises the chat so far into a compaction block
    // at the start of its reply (Anthropic's threshold compaction). The
    // model list says it per model (ModelOption::compact_trigger); 0 asks for
    // no summaries, and a chat that holds one is then sent whole.
    unsigned       compact_trigger{0};
};

// Every provider this build can talk to, in the order setup lists them.
inline const std::vector<ProviderProfile>& provider_profiles()
{
    static const std::vector<ProviderProfile> rows{
        // JusPrin's own gateway. Its models are aliases ("slicer-1") that the
        // gateway maps to a provider's model, and each alias says which wire
        // format it is served in; account_profile() turns this row into the
        // one a chat talks to. max_tokens serves the Anthropic format.
        // The server the account signs in to is derived from this endpoint.
        // It is JusPrin's host, not Obico's: the server decides by host which
        // brand's accounts a sign-in uses, and JusPrin's are its own.
        // User-Agent names this JusPrin release to the server.
        {"jusprin", ProviderFamily::Responses, "https://jusprinv2.obico.io/ent/jusprin/v2/responses", AuthStyle::Bearer,
         "slicer-1", "JusPrin", {{"User-Agent", Updates::user_agent()}}, 64000, {}, true},
        {"openai", ProviderFamily::Responses, "https://api.openai.com/v1/responses", AuthStyle::Bearer, "gpt-5.4-mini", "OpenAI", {}, 0},
        // OpenRouter serves the Responses API. The default is the model the
        // OpenAI row uses, so the behaviour is the one already evaluated.
        // X-Title names the app in OpenRouter's usage pages. OpenRouter
        // also reads HTTP-Referer, the app's website, to give it a page of
        // its own; this build has no website constant to send, so it sends
        // none. Its web search is a tool of its own, for any model it serves.
        {"openrouter", ProviderFamily::Responses, "https://openrouter.ai/api/v1/responses", AuthStyle::Bearer,
         "openai/gpt-5.4-mini", "OpenRouter", {{"X-Title", "JusPrin"}}, 0, {}, false, "openrouter:web_search"},
        // The Messages API. max_tokens is required there and also bounds the
        // model's thinking, which this model cannot turn off; 64000 is the
        // value Anthropic suggests for streaming requests.
        {"anthropic", ProviderFamily::Anthropic, "https://api.anthropic.com/v1/messages", AuthStyle::ApiKeyHeader,
         "claude-opus-5-5", "Anthropic", {{"anthropic-version", "2023-06-01"}}, 64000},
        // A model on this computer, served by Ollama, LM Studio or another
        // app with an OpenAI-style Responses endpoint. The endpoint and the
        // model are the ones the person set up; the row has neither. It has
        // no web search of its own.
        {"local", ProviderFamily::Responses, {}, AuthStyle::None, {}, "the model on this computer", {}, 0, {}, false, {}, true},
    };
    return rows;
}

// The row for a provider id, or null when this build has none.
inline const ProviderProfile* profile_for(const std::string& id)
{
    for (const ProviderProfile& profile : provider_profiles())
        if (profile.id == id)
            return &profile;
    return nullptr;
}

inline const ProviderProfile& openai_profile() { return *profile_for("openai"); }

// The provider id of a model on this computer.
inline constexpr const char* kLocalProvider = "local";

// The address a person enters for the app that runs their model, as the app
// keeps it: "http://" added when no scheme is given, and a trailing "/" or
// "/v1" left off, so "localhost:11434/v1/" is "http://localhost:11434".
inline std::string normalized_local_address(std::string address)
{
    const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    while (!address.empty() && blank(address.front()))
        address.erase(address.begin());
    while (!address.empty() && blank(address.back()))
        address.pop_back();
    if (address.empty())
        return address;
    if (address.find("://") == std::string::npos)
        address = "http://" + address;
    while (!address.empty() && address.back() == '/')
        address.pop_back();
    if (address.size() >= 3 && address.compare(address.size() - 3, 3, "/v1") == 0)
        address.erase(address.size() - 3);
    while (!address.empty() && address.back() == '/')
        address.pop_back();
    return address;
}

// Whether a normalized_local_address() is one: http or https, an optional
// sign-in, a host, an optional port and an optional plain path, nothing else.
// The host is whatever the person's network calls it, such as "my_pc" or
// "büro-pc"; only what cannot be in one is refused. A Markdown link pasted
// whole, "http://127.0.0.1:5001/v1](http://127.0.0.1:5001", is not an address.
inline bool usable_local_address(const std::string& normalized)
{
    static const std::regex address(R"re(https?://([^\s/?#@\[\]()<>"'`\\]+@)?)re"
                                    R"re(([^\s/?#@:\[\]()<>"'`\\]+|\[[0-9A-Fa-f:.]+(%[A-Za-z0-9._~%-]+)?\]))re"
                                    R"re((:[0-9]{1,5})?(/[A-Za-z0-9._~%-]*)*)re",
                                    std::regex::icase);
    return std::regex_match(normalized, address);
}

// The address to show the person whose address is not usable: the first one
// in what they typed, such as "http://127.0.0.1:5001" in a pasted link, so
// the example has their own port; Ollama's when there is none.
inline std::string local_address_example(const std::string& typed)
{
    static const std::regex address(R"((https?://)?((localhost|[0-9]{1,3}(\.[0-9]{1,3}){3}|\[[0-9A-Fa-f:.]+\])(:[0-9]{1,5})?))",
                                    std::regex::icase);
    std::smatch found;
    if (std::regex_search(typed, found, address))
        return (found[1].matched ? found[1].str() : std::string("http://")) + found[2].str();
    return "http://127.0.0.1:11434";
}

// The Responses endpoint at a local address.
inline std::string local_endpoint(const std::string& address) { return normalized_local_address(address) + "/v1/responses"; }

// The address as the person reads it in a sentence: no scheme, no path,
// "127.0.0.1:11434".
inline std::string local_address_shown(const std::string& address_or_endpoint)
{
    std::string shown = normalized_local_address(address_or_endpoint);
    if (const std::size_t scheme = shown.find("://"); scheme != std::string::npos)
        shown.erase(0, scheme + 3);
    if (const std::size_t path = shown.find('/'); path != std::string::npos)
        shown.erase(path);
    return shown;
}

// The row of a model on this computer, named by the app that runs it as
// setup found it ("Ollama"), or by its address when setup could not tell:
// that app's own words are shown after this name. `max_output_tokens` is the
// output limit the person set for it, 0 for none.
inline ProviderProfile local_profile(const std::string& runtime, const std::string& address_or_endpoint, unsigned max_output_tokens = 0)
{
    ProviderProfile profile = *profile_for(kLocalProvider);
    profile.display_name    = runtime.empty() ? local_address_shown(address_or_endpoint) : runtime;
    profile.max_tokens      = max_output_tokens;
    return profile;
}

// The provider a JusPrin account signs in to.
inline const ProviderProfile& account_provider()
{
    for (const ProviderProfile& profile : provider_profiles())
        if (profile.account_sign_in)
            return profile;
    throw std::logic_error("provider_profiles() has no account provider");
}

// The wire formats JusPrin's gateway serves a model in, as its model list
// names them, and the endpoint each one is posted to beside the other.
inline constexpr const char* kFormatAnthropic = "anthropic";
inline constexpr const char* kFormatResponses = "responses";

// The wire format a family speaks, named as the gateway names it. A chat's
// record is kept in one.
inline const char* wire_format(ProviderFamily family)
{
    return family == ProviderFamily::Anthropic ? kFormatAnthropic : kFormatResponses;
}

// Whether a fired skill is shown on the request that fired it only. The
// Messages API can clear it from the turns after (a turn-scoped system
// message, behind a beta header); JusPrin's gateway sends only the headers
// it is configured with, so through it skills stay in place, as they do on
// Responses, which has no such message.
inline bool clears_skills(const ProviderProfile& profile)
{
    return profile.family == ProviderFamily::Anthropic && !profile.account_sign_in;
}

// The beta that turn-scoped system messages need.
inline constexpr const char* kClearAtBeta = "mid-conversation-system-clear-at-2026-08-21";

// Anthropic's threshold compaction: the beta it needs, the trigger the app
// uses for a model Anthropic's own list says supports it (Anthropic's
// default), and the summary's instructions. With tools defined the model can
// call one instead of summarising, which leaves the block empty; these are
// the words Anthropic recommends against that, and the ones tested live on
// 2026-12-03. Other words need a new live test.
inline constexpr const char* kCompactBeta           = "compact-2026-01-12";
inline constexpr unsigned    kDefaultCompactTrigger = 150000;
inline constexpr const char* kCompactInstructions =
    "Summarize the transcript inside <summary></summary> tags. Include relevant information in the summary for "
    "continuing the task in the next context window. Do not call any tools while writing this summary; respond with "
    "text only.";

// An account provider's row as one model is served: the family the format
// names, posted to that format's endpoint next to `endpoint` (the last path
// segment is replaced, so an override or a self-hosted server moves both).
// Null for a format this build does not speak.
inline std::optional<ProviderProfile> account_profile(const ProviderProfile& row, const std::string& endpoint,
                                                      const std::string& format)
{
    ProviderProfile profile = row;
    if (format == kFormatAnthropic)
        profile.family = ProviderFamily::Anthropic;
    else if (format == kFormatResponses)
        profile.family = ProviderFamily::Responses;
    else
        return std::nullopt;
    const std::string base  = endpoint.empty() ? row.endpoint : endpoint;
    const std::size_t slash = base.rfind('/');
    profile.endpoint = (slash == std::string::npos ? base : base.substr(0, slash + 1)) +
                       (format == kFormatAnthropic ? "messages" : "responses");
    return profile;
}

} // namespace Slic3r::GUI::JusPrin::Agent
