#pragma once

#include "AgentService.hpp"
#include "AgentSetup.hpp"
#include "LocalModelSetup.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r { class AppConfig; }

namespace Slic3r::GUI::JusPrin::Agent {

class IChatModelSource;

struct AgentRuntime
{
    AgentServicePtr      service;
    AgentAvailability    availability{AgentAvailability::Unavailable};
    std::string          provider;
    std::string          unavailable_reason;
    // Verifies and stores credentials entered in the Agent dock. Always
    // present: setup is what an unconfigured build offers.
    AgentSetupServicePtr setup;
};

// Reads the Agent's choices and provider key from AppConfig. Project/recovery
// state never receives credentials.
AgentRuntime load_agent_runtime(AppConfig* config);

// Shared provider credential lookup for bounded, non-conversational features
// such as printer recognition. The key is an AppConfig item, "<provider>_api_key"
// in the Agent section, rather than an OS credential-store entry: macOS asks
// for the login password whenever a differently signed build reads a Keychain
// entry, which every unsigned rebuild is.
std::string load_provider_api_key(const AppConfig* config, const std::string& provider);

// The model on this computer the person set up (LocalModelRecord), kept as
// AppConfig items beside the keys.
std::optional<LocalModelRecord> load_local_model(const AppConfig* config);
// Stores it and saves at once. It becomes what new chats start with only when
// no other provider is set up (Kenneth, 2026-11-24: "No, stay separate").
void store_local_model(AppConfig* config, const LocalModelRecord& record);
// Forgets it and saves at once; new chats then start with the first provider
// still set up.
void remove_local_model(AppConfig* config);

// The providers a chat can use, in setup's order: those with a stored key or
// sign-in, and the model on this computer once it is set up.
std::vector<std::string> configured_chat_providers(const AppConfig* config);

// The setup service the Agent dock drives: it verifies a candidate key
// against the live provider and, on success, stores it and records the
// non-secret choices load_agent_runtime() reads on the next launch.
AgentSetupServicePtr make_agent_setup(AppConfig* config);

// Signing in to a JusPrin account: the account is stored where the Agent's
// keys are, and signing in makes it the Agent's provider.
CloudSignInPtr make_cloud_sign_in(AppConfig* config);
// On the server the account signs in to: where the app asks for a link that
// opens one of the server's pages signed in as the account, and the account
// itself, which DELETE deletes.
std::string cloud_web_link_url(const AppConfig* config);
std::string cloud_account_url(const AppConfig* config);
// Whether `url` is the address on that server its pages end at, which closes
// the sheet they are shown in: a checkout, a plan change or a cancel is done.
bool is_cloud_web_done(const AppConfig* config, const std::string& url);
// Where a print report goes, and the account's token; empty when signed out.
std::string cloud_print_reports_url(const AppConfig* config);
// Where the app says it started (Updates::report_launch); no token goes with it.
std::string cloud_launches_url(const AppConfig* config);
// True when the environment points the app at a server other than the
// settings file's: JUSPRIN_SERVER_URL, or the Agent endpoint override.
bool cloud_server_overridden();
std::string cloud_account_token(const AppConfig* config);
// The signed-in account's number on the server; empty when signed out.
std::string cloud_account_id(const AppConfig* config);

// The docked Agent's per-chat models: every provider with a stored key, the
// default provider setup recorded, agents built from those keys, and each
// provider's model list fetched from the provider. `post` runs a callback on
// the GUI thread; the lists arrive through it.
std::shared_ptr<IChatModelSource> make_chat_model_source(AppConfig* config,
                                                         std::function<void(std::function<void()>)> post);

} // namespace Slic3r::GUI::JusPrin::Agent
