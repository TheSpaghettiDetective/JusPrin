#include "AgentConfiguration.hpp"

#include "AgentHost.hpp"
#include "AgentProtocol.hpp"
#include "CloudSignInMachine.hpp"
#include "LocalModelSetup.hpp"
#include "ModelCatalog.hpp"
#include "ModelCatalogFetch.hpp"
#include "OpenAIResponsesAgent.hpp"
#include "ProviderFactory.hpp"
#include "ProviderProfile.hpp"
#include "ToolRegistry.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/JusPrin/Support/ErrorReport.hpp"
#include "slic3r/GUI/JusPrin/Support/PageLanguage.hpp"
#include "slic3r/GUI/JusPrin/Support/SentryClient.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r::GUI::JusPrin::Agent {

namespace {

constexpr const char* kSection = "jusprin_agent";

// A server named here, such as a staging or self-hosted one, is the one the
// account signs in to instead of the default.
constexpr const char* kServerSection = "jusprin_server";

std::string api_key_item_for(const std::string& provider) { return provider + "_api_key"; }
// An account provider keeps the account's email, its number and the wire
// format of each of its models beside the token.
std::string account_item_for(const std::string& provider) { return provider + "_account"; }
std::string formats_item_for(const std::string& provider) { return provider + "_model_formats"; }
std::string account_id_item_for(const std::string& provider) { return provider + "_account_id"; }
// The size each model's chats are summarised at, as its provider's list last
// said, kept so an agent built before the list is read again has it.
std::string compact_triggers_item_for(const std::string& provider) { return provider + "_compact_triggers"; }

// The server JUSPRIN_SERVER_URL names, otherwise the settings file's. The
// variable lets a test run reach a staging server without writing a settings
// file before launch.
std::string server_base_url(const AppConfig* config)
{
    if (const char* chosen = std::getenv("JUSPRIN_SERVER_URL"); chosen != nullptr && *chosen != '\0')
        return chosen;
    return config == nullptr ? std::string() : config->get(kServerSection, "base_url");
}

// Where an account provider's gateway is: on the server named above, or the
// row's own.
std::string cloud_gateway(const AppConfig* config, const ProviderProfile& row)
{
    std::string base = server_base_url(config);
    while (!base.empty() && base.back() == '/')
        base.pop_back();
    return base.empty() ? row.endpoint : base + "/ent/jusprin/v2/responses";
}

// The endpoint a provider is reached at, where it is not the row's: the
// developer's override for any provider, or an account provider's gateway.
std::string endpoint_for(const AppConfig* config, const ProviderProfile& profile)
{
    if (std::string override_endpoint = agent_endpoint_override(); !override_endpoint.empty())
        return override_endpoint;
    return profile.account_sign_in ? cloud_gateway(config, profile) : std::string();
}

std::vector<std::pair<std::string, std::string>> stored_formats(const AppConfig* config, const std::string& provider)
{
    std::vector<std::pair<std::string, std::string>> formats;
    if (config == nullptr)
        return formats;
    const nlohmann::json stored = nlohmann::json::parse(config->get(kSection, formats_item_for(provider)), nullptr, false);
    if (stored.is_object())
        for (const auto& [model, format] : stored.items())
            if (format.is_string())
                formats.emplace_back(model, format.get<std::string>());
    return formats;
}

void store_formats(AppConfig* config, const std::string& provider, const std::vector<std::pair<std::string, std::string>>& formats)
{
    nlohmann::json stored = nlohmann::json::object();
    for (const auto& [model, format] : formats)
        stored[model] = format;
    config->set(kSection, formats_item_for(provider), stored.dump());
}

void store_compact_triggers(AppConfig* config, const std::string& provider, const std::vector<std::pair<std::string, unsigned>>& triggers)
{
    nlohmann::json stored = nlohmann::json::object();
    for (const auto& [model, trigger] : triggers)
        stored[model] = trigger;
    config->set(kSection, compact_triggers_item_for(provider), stored.dump());
}

// 0 when the list did not name one, or has not been read.
unsigned stored_compact_trigger(const AppConfig* config, const std::string& provider, const std::string& model)
{
    if (config == nullptr)
        return 0;
    const nlohmann::json stored = nlohmann::json::parse(config->get(kSection, compact_triggers_item_for(provider)), nullptr, false);
    return stored.is_object() && stored.contains(model) && stored[model].is_number_unsigned() ? stored[model].get<unsigned>() : 0;
}

std::string stored_format(const AppConfig* config, const std::string& provider, const std::string& model)
{
    for (const auto& [listed, format] : stored_formats(config, provider))
        if (listed == model)
            return format;
    return {};
}

void save_now(AppConfig& config);

// The model on this computer's items.
constexpr const char* kLocalAddress = "local_address";
constexpr const char* kLocalModel   = "local_model";
constexpr const char* kLocalRuntime = "local_runtime";
constexpr const char* kLocalImages  = "local_images";
constexpr const char* kLocalMaxOutputTokens = "local_max_output_tokens";

bool provider_set_up(const AppConfig* config, const ProviderProfile& profile)
{
    if (profile.on_this_computer)
        return !config->get(kSection, kLocalAddress).empty() && !config->get(kSection, kLocalModel).empty();
    return !config->get(kSection, api_key_item_for(profile.id)).empty();
}

// A chat without a choice of its own talks to the recorded provider; once
// `removed` is no longer set up, that is the first provider that still is.
void move_default_off(AppConfig* config, const std::string& removed)
{
    if (config->get(kSection, "provider") != removed)
        return;
    for (const ProviderProfile& profile : provider_profiles())
        if (profile.id != removed && provider_set_up(config, profile)) {
            config->set(kSection, "provider", profile.id);
            return;
        }
}

// Deletes a provider's stored key, and an account's email and formats with
// it. A chat without a choice of its own talks to the recorded provider; once
// its key is gone, that is the first provider that still has one. Remove and
// Sign out are drawn only on a stored key.
void remove_provider_key(AppConfig* config, const std::string& provider)
{
    if (config == nullptr)
        throw std::logic_error("jusprin-agent-setup: removing a key with no settings");
    if (config->get(kSection, api_key_item_for(provider)).empty())
        throw RuntimeError("jusprin-agent-setup: removing the key of " + provider + ", which has none stored");
    config->erase(kSection, api_key_item_for(provider));
    config->erase(kSection, account_item_for(provider));
    config->erase(kSection, formats_item_for(provider));
    config->erase(kSection, compact_triggers_item_for(provider));
    config->erase(kSection, account_id_item_for(provider));
    if (provider == account_provider().id)
        sentry_set_account({});
    move_default_off(config, provider);
    // Saved now, as a stored key is: the person was just told it is gone.
    save_now(*config);
}

ProviderListeners logging_listeners()
{
    ProviderListeners listeners;
    // Refused tool calls never reach a card or the activity list; the log is
    // where a wrong call can be read afterwards.
    listeners.refusal = [](const std::string& tool, const std::string& arguments, const std::string& code) {
        BOOST_LOG_TRIVIAL(warning) << "Agent tool call refused (" << code << "): " << tool << " " << arguments.substr(0, 1024);
        // A call over a tool's count limit that the refusal does not name to
        // the model is reported, only when automatic reports are on: only we
        // can name the limit or raise it. Other refusals are not reported.
        const ToolDefinition* definition = ToolRegistry::instance().find(tool);
        if (definition == nullptr)
            return;
        if (const std::string counts = ToolRegistry::instance().count_not_named(*definition, arguments); !counts.empty())
            report_if_automatic("calling the tool " + tool, "Refused: " + counts);
    };
    listeners.request = request_log_writer(std::filesystem::u8path(data_dir()) / "jusprin" / "request-log");
    return listeners;
}

// Writes the settings file at once. AppConfig::save() leaves the settings
// unsaved when the file could not be written.
void save_now(AppConfig& config)
{
    config.save();
    if (config.dirty())
        throw std::runtime_error("AppConfig::save() could not write the settings file");
}

bool configured_true(const AppConfig* config, const char* key)
{
    if (config == nullptr)
        return false;
    const std::string value = config->get(kSection, key);
    return value == "true" || value == "1";
}

} // namespace

std::string load_provider_api_key(const AppConfig* config, const std::string& provider)
{
    return config == nullptr ? std::string() : config->get(kSection, api_key_item_for(provider));
}

std::optional<LocalModelRecord> load_local_model(const AppConfig* config)
{
    if (config == nullptr || !provider_set_up(config, *profile_for(kLocalProvider)))
        return std::nullopt;
    LocalModelRecord record;
    record.address = config->get(kSection, kLocalAddress);
    record.model   = config->get(kSection, kLocalModel);
    record.runtime = config->get(kSection, kLocalRuntime);
    record.images  = config->get(kSection, kLocalImages) != "false";
    // Only ever written from a whole number; anything else is no limit.
    const std::string limit = config->get(kSection, kLocalMaxOutputTokens);
    if (!limit.empty() && limit.size() <= 9 && std::all_of(limit.begin(), limit.end(), [](unsigned char c) { return std::isdigit(c); }))
        record.max_output_tokens = static_cast<unsigned>(std::stoul(limit));
    return record;
}

void store_local_model(AppConfig* config, const LocalModelRecord& record)
{
    if (config == nullptr)
        throw std::logic_error("jusprin-agent-setup: storing a local model with no settings");
    if (record.address.empty() || record.model.empty())
        throw std::logic_error("jusprin-agent-setup: storing a local model with no address or model");
    bool other_set_up = false;
    for (const ProviderProfile& profile : provider_profiles())
        if (!profile.on_this_computer && provider_set_up(config, profile))
            other_set_up = true;
    config->set(kSection, kLocalAddress, record.address);
    config->set(kSection, kLocalModel, record.model);
    config->set(kSection, kLocalRuntime, record.runtime);
    config->set(kSection, kLocalImages, record.images ? "true" : "false");
    if (record.max_output_tokens > 0)
        config->set(kSection, kLocalMaxOutputTokens, std::to_string(record.max_output_tokens));
    else
        config->erase(kSection, kLocalMaxOutputTokens);
    config->set(kSection, "enabled", "true");
    if (!other_set_up)
        config->set(kSection, "provider", kLocalProvider);
    save_now(*config);
}

void remove_local_model(AppConfig* config)
{
    if (config == nullptr)
        throw std::logic_error("jusprin-agent-setup: removing a local model with no settings");
    if (!load_local_model(config))
        throw RuntimeError("jusprin-agent-setup: removing the local model, which is not set up");
    for (const char* item : {kLocalAddress, kLocalModel, kLocalRuntime, kLocalImages, kLocalMaxOutputTokens})
        config->erase(kSection, item);
    move_default_off(config, kLocalProvider);
    save_now(*config);
}

std::vector<std::string> configured_chat_providers(const AppConfig* config)
{
    std::vector<std::string> providers;
    if (!configured_true(config, "enabled"))
        return providers;
    // Consent is to sending chats to a provider's servers; a model on this
    // computer sends nothing off it.
    const bool consent = configured_true(config, "cloud_consent");
    for (const ProviderProfile& profile : provider_profiles())
        if ((profile.on_this_computer || consent) && provider_set_up(config, profile))
            providers.push_back(profile.id);
    return providers;
}

AgentRuntime load_agent_runtime(AppConfig* config)
{
    AgentSettings settings;
    settings.enabled       = configured_true(config, "enabled");
    settings.cloud_consent = configured_true(config, "cloud_consent");
    if (config != nullptr) {
        settings.provider = config->get(kSection, "provider");
        settings.model    = config->get(kSection, "model");
    }
    settings.api_key = load_provider_api_key(config, settings.provider.empty() ? "openai" : settings.provider);
    if (const ProviderProfile* profile = profile_for(settings.provider); profile != nullptr && profile->account_sign_in) {
        settings.format   = stored_format(config, profile->id, settings.model.empty() ? profile->model : settings.model);
        settings.endpoint = cloud_gateway(config, *profile);
    }
    if (const ProviderProfile* profile = profile_for(settings.provider); profile != nullptr)
        settings.compact_trigger = stored_compact_trigger(config, profile->id, settings.model.empty() ? profile->model : settings.model);
    if (settings.provider == kLocalProvider) {
        if (const std::optional<LocalModelRecord> local = load_local_model(config)) {
            settings.model    = local->model;
            settings.endpoint = local_endpoint(local->address);
            settings.runtime  = local->runtime;
            settings.max_output_tokens = local->max_output_tokens;
        }
    }
    AgentRuntime runtime = resolve_agent_runtime(settings, agent_endpoint_override(), &make_openai_http_transport, logging_listeners());
    runtime.setup        = make_agent_setup(config);
    return runtime;
}

AgentSetupServicePtr make_agent_setup(AppConfig* config)
{
    // Committing is the only part of setup that touches the machine, so it
    // lives here rather than in the GUI-free probe. Reaching this point means
    // the user read what the dock says about the provider billing them and
    // about the key staying on this machine, and chose to continue: that is
    // the cloud consent load_agent_runtime() requires on the next launch.
    auto commit = [config](const SetupCredentials& credentials) {
        config->set(kSection, api_key_item_for(credentials.provider), credentials.api_key);
        config->set(kSection, "provider", credentials.provider);
        config->set(kSection, "enabled", "true");
        config->set(kSection, "cloud_consent", "true");
        if (!credentials.model.empty())
            config->set(kSection, "model", credentials.model);
        // Written now, not at the next routine save, so a crash after setup
        // does not lose a key the user was just told is stored.
        save_now(*config);
    };
    ProviderKeySetup::KeyStore keys;
    keys.load   = [config](const std::string& provider) { return load_provider_api_key(config, provider); };
    keys.remove = [config](const std::string& provider) { remove_provider_key(config, provider); };
    LocalModelSetup::Store local;
    local.load   = [config]() { return load_local_model(config); };
    local.store  = [config](const LocalModelRecord& record) { store_local_model(config, record); };
    local.remove = [config]() { remove_local_model(config); };
    return std::make_shared<ProviderKeySetup>(&make_openai_http_transport, std::move(commit), std::move(keys),
                                              agent_endpoint_override(), ProviderKeySetup::Clock{},
                                              make_cloud_sign_in(config),
                                              std::make_shared<LocalModelSetup>(&fetch_local_app, &make_openai_http_transport,
                                                                                std::move(local)));
}

std::string cloud_web_link_url(const AppConfig* config)
{
    return cloud_server_from_gateway(endpoint_for(config, account_provider())) + "/ent/jusprin/v2/web_link";
}

std::string cloud_account_url(const AppConfig* config)
{
    return cloud_server_from_gateway(endpoint_for(config, account_provider())) + "/ent/jusprin/v2/account";
}

bool is_cloud_web_done(const AppConfig* config, const std::string& url)
{
    const std::string done = cloud_server_from_gateway(endpoint_for(config, account_provider())) + "/ent/jusprin/v2/web/done";
    return url.compare(0, done.size(), done) == 0 &&
           (url.size() == done.size() || std::string("/?#").find(url[done.size()]) != std::string::npos);
}

std::string cloud_print_reports_url(const AppConfig* config)
{
    return cloud_server_from_gateway(endpoint_for(config, account_provider())) + "/ent/jusprin/v2/print_reports";
}

std::string cloud_launches_url(const AppConfig* config)
{
    return cloud_server_from_gateway(endpoint_for(config, account_provider())) + "/ent/jusprin/v2/launches";
}

bool cloud_server_overridden()
{
    return !server_base_url(nullptr).empty() || !agent_endpoint_override().empty();
}

std::string cloud_account_token(const AppConfig* config)
{
    return load_provider_api_key(config, account_provider().id);
}

std::string cloud_account_id(const AppConfig* config)
{
    return config == nullptr ? std::string() : config->get(kSection, account_id_item_for(account_provider().id));
}

CloudSignInPtr make_cloud_sign_in(AppConfig* config)
{
    const ProviderProfile& row     = account_provider();
    const std::string      gateway = endpoint_for(config, row);
    CloudAccountStore      store;
    store.load = [config, id = row.id]() -> std::optional<CloudAccountRecord> {
        if (config == nullptr)
            return std::nullopt;
        CloudAccountRecord record;
        record.token   = config->get(kSection, api_key_item_for(id));
        record.email   = config->get(kSection, account_item_for(id));
        record.formats = stored_formats(config, id);
        record.account_id = config->get(kSection, account_id_item_for(id));
        return record;
    };
    // Signing in is choosing the account as the Agent's provider, after the
    // account row told the person what goes to JusPrin and on to the model's
    // provider: the same choices and consent a verified key records.
    store.save = [config, id = row.id](const CloudAccountRecord& record) {
        config->set(kSection, api_key_item_for(id), record.token);
        config->set(kSection, account_item_for(id), record.email);
        store_formats(config, id, record.formats);
        store_compact_triggers(config, id, record.compact_triggers);
        config->set(kSection, account_id_item_for(id), record.account_id);
        sentry_set_account(record.account_id);
        config->set(kSection, "provider", id);
        config->set(kSection, "enabled", "true");
        config->set(kSection, "cloud_consent", "true");
        save_now(*config);
    };
    store.erase = [config, id = row.id]() { remove_provider_key(config, id); };
    auto agents = [row, gateway](const std::string& token, const std::string& model, const std::string& format,
                                 unsigned compact_trigger) -> AgentServicePtr {
        std::optional<ProviderProfile> served = account_profile(row, gateway, format);
        if (!served)
            return nullptr;
        served->compact_trigger = compact_trigger;
        return make_provider_agent(*served, token, model, {}, make_openai_http_transport(), logging_listeners());
    };
    return std::make_shared<CloudSignIn>(cloud_server_from_gateway(gateway), gateway, row.model, make_cloud_account_deps(),
                                         std::move(store), std::move(agents));
}

namespace {

// The account's row with the app's language, so the server's sentences in
// the answer come back in it.
ProviderProfile in_app_language(ProviderProfile profile)
{
    if (const std::string language = server_language(); !language.empty())
        profile.headers.push_back({"Accept-Language", language});
    return profile;
}

class AppConfigChatModelSource final : public IChatModelSource
{
public:
    AppConfigChatModelSource(AppConfig* config, std::function<void(std::function<void()>)> post)
        : m_config(config), m_post(std::move(post)), m_cancelled(std::make_shared<std::atomic<bool>>(false))
    {}
    // A list still on its way is dropped rather than delivered to a host
    // that is gone.
    ~AppConfigChatModelSource() override { *m_cancelled = true; }

    // Read each time: setup may have stored a key since the last turn.
    std::vector<std::string> configured_providers() const override
    {
        return configured_chat_providers(m_config);
    }

    std::string default_provider() const override
    {
        const std::string provider = m_config == nullptr ? std::string() : m_config->get(kSection, "provider");
        return provider.empty() ? "openai" : provider;
    }

    AgentServicePtr make_agent(const ChatModelChoice& choice) override
    {
        const ProviderProfile* row = profile_for(choice.provider);
        if (row != nullptr && row->on_this_computer) {
            const std::optional<LocalModelRecord> local = load_local_model(m_config);
            if (!local)
                return nullptr;
            return make_provider_agent(local_profile(local->runtime, local->address, local->max_output_tokens), {}, choice.model, local_endpoint(local->address),
                                       make_openai_http_transport(), logging_listeners());
        }
        const std::string key = load_provider_api_key(m_config, choice.provider);
        if (row == nullptr || key.empty())
            return nullptr;
        ProviderProfile profile = *row;
        profile.effort          = choice.effort;
        profile.compact_trigger = stored_compact_trigger(m_config, choice.provider, choice.model);
        if (!row->account_sign_in)
            return make_provider_agent(profile, key, choice.model, agent_endpoint_override(), make_openai_http_transport(),
                                       logging_listeners());
        const std::optional<ProviderProfile> served = account_profile(profile, endpoint_for(m_config, *row), choice.format);
        if (!served)
            return nullptr;
        return make_provider_agent(*served, key, choice.model, {}, make_openai_http_transport(), logging_listeners());
    }

    std::string default_model(const std::string& provider) const override
    {
        if (provider == kLocalProvider) {
            const std::optional<LocalModelRecord> local = load_local_model(m_config);
            return local ? local->model : std::string();
        }
        return IChatModelSource::default_model(provider);
    }

    std::string runtime(const std::string& provider) const override
    {
        const std::optional<LocalModelRecord> local = provider == kLocalProvider ? load_local_model(m_config) : std::nullopt;
        return local ? local->runtime : std::string();
    }

    std::string model_format(const std::string& provider, const std::string& model) const override
    {
        return stored_format(m_config, provider, model);
    }

    void fetch_account(AccountDone done) override
    {
        for (const std::string& provider : configured_providers()) {
            const ProviderProfile* profile = profile_for(provider);
            if (profile == nullptr || !profile->account_sign_in)
                continue;
            const std::string token = load_provider_api_key(m_config, provider);
            Agent::fetch_account(in_app_language(*profile), token, endpoint_for(m_config, *profile), m_cancelled,
                                 [post = m_post, done = std::move(done), config = m_config, provider,
                                  token](std::optional<nlohmann::json> account) {
                                     post([done, account = std::move(account), config, provider, token]() mutable {
                                         // The account signed out, or another signed in, while this
                                         // was read: the answer is not the one signed in now.
                                         if (load_provider_api_key(config, provider) == token)
                                             done(std::move(account));
                                     });
                                 });
            return;
        }
        done(std::nullopt);
    }

    // Signed out, the server is asked with no token: it then offers sign-up.
    void fetch_account_box(AccountBoxDone done) override
    {
        const std::string url = cloud_server_from_gateway(endpoint_for(m_config, account_provider())) + "/ent/jusprin/v2/account_box";
        Agent::fetch_account_box(in_app_language(account_provider()), cloud_account_token(m_config), url, m_cancelled,
                                 [post = m_post, done = std::move(done)](std::optional<std::string> html) {
                                     post([done, html = std::move(html)]() mutable { done(std::move(html)); });
                                 });
    }

    void delete_account(DeleteAccountDone done) override
    {
        const std::string token = cloud_account_token(m_config);
        if (token.empty()) {
            done(false, std::nullopt);
            return;
        }
        Agent::delete_account(account_provider(), token, cloud_account_url(m_config), m_cancelled,
                              [post = m_post, done = std::move(done)](bool deleted, std::optional<AgentError> failure) {
                                  post([done, deleted, failure] { done(deleted, failure); });
                              });
    }

    void list_models(const std::string& provider, ModelsDone done) override
    {
        const ProviderProfile* profile = profile_for(provider);
        // The model on this computer is the one setup checked; its app's
        // list is not asked again.
        if (profile != nullptr && profile->on_this_computer) {
            std::vector<ModelOption> models;
            if (const std::optional<LocalModelRecord> local = load_local_model(m_config)) {
                ModelOption option;
                option.id     = local->model;
                option.label  = local->model;
                option.images = local->images;
                models.push_back(std::move(option));
            }
            m_post([done = std::move(done), models = std::move(models)]() mutable {
                done(!models.empty(), std::move(models), false, {});
            });
            return;
        }
        const std::string key = load_provider_api_key(m_config, provider);
        if (profile == nullptr || key.empty()) {
            done(false, {}, false, {});
            return;
        }
        fetch_model_list(*profile, key, endpoint_for(m_config, *profile), m_cancelled,
                         [post = m_post, done = std::move(done), provider, config = m_config,
                          account = profile->account_sign_in](ModelListResult result) {
                             if (!result.ok)
                                 BOOST_LOG_TRIVIAL(warning) << "Agent model list for " << provider << ": " << result.error;
                             post([done, result = std::move(result), provider, config, account]() mutable {
                                 // An account's list says which format each model
                                 // is served in now; chats not yet started go by it.
                                 // Every list says which models summarise chats, for
                                 // the agents built from here on.
                                 if (result.ok && config != nullptr) {
                                     std::vector<std::pair<std::string, std::string>> formats;
                                     std::vector<std::pair<std::string, unsigned>>    triggers;
                                     for (const ModelOption& option : result.models) {
                                         formats.emplace_back(option.id, option.format);
                                         if (option.compact_trigger > 0)
                                             triggers.emplace_back(option.id, option.compact_trigger);
                                     }
                                     if (account)
                                         store_formats(config, provider, formats);
                                     store_compact_triggers(config, provider, triggers);
                                     save_now(*config);
                                 }
                                 done(result.ok, std::move(result.models), result.refused,
                                      std::move(result.update_message));
                             });
                         });
    }

private:
    AppConfig*                                  m_config;
    std::function<void(std::function<void()>)>  m_post;
    std::shared_ptr<std::atomic<bool>>          m_cancelled;
};

} // namespace

std::shared_ptr<IChatModelSource> make_chat_model_source(AppConfig* config, std::function<void(std::function<void()>)> post)
{
    return std::make_shared<AppConfigChatModelSource>(config, std::move(post));
}

} // namespace Slic3r::GUI::JusPrin::Agent
