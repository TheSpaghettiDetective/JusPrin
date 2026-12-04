#pragma once

// Signing in to a JusPrin account, which is how the "jusprin" provider gets
// its credential: an OAuth2 access token from the JusPrin server, used as the
// gateway's bearer token where another provider takes an API key.
//
// Sign-in is the authorization code flow with PKCE in the system browser,
// answered on a loopback port (RFC 8252); the server accepts any port on its
// http://127.0.0.1/callback redirect. Or it stays in the app: the person
// types an address and picks a code the server emails or the account's
// password. The server's auth endpoints are django-allauth's API for apps,
// and answer either with the same kind of token. Finishing a sign-in, and checking a
// token the app already holds (one imported from JusPrin v1, or the stored
// one), are the same step: ask the server who the account is and which
// models it serves this account, in which wire format. A token that passes
// that step is stored with the answers, and the agent built from it is handed
// over the way key setup hands over its verified agent.
//
// GUI-free and poll-driven like ProviderKeySetup: the browser, the loopback
// server and HTTP are injected, their callbacks may arrive on any thread and
// only queue, and outcomes are released from poll() on the owner's thread.

#include "AgentService.hpp"
#include "ModelCatalog.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r::GUI::JusPrin::Agent {

// Every byte but A-Z, a-z, 0-9 and -_.~ as %XX: for a query string, or a
// header value that may hold any UTF-8.
std::string percent_encoded(const std::string& text);

// The application JusPrin 2 is registered as on the JusPrin server: a public
// client using the authorization code grant, added by hand in the server's
// admin like v1's "JusPrin" application.
inline constexpr const char* kCloudClientId = "JusPrin2";
// The loopback port the browser is sent back to. Fixed, because OrcaSlicer's
// loopback server takes a port, not one the system picks; any port is
// accepted by the server.
inline constexpr unsigned short kCloudCallbackPort = 41172;

struct CloudAuthorization
{
    std::string    authorize_url; // the page the browser opens
    std::string    token_url;
    std::string    client_id;
    std::string    redirect_uri;
    std::string    scope;
    std::string    state;
    std::string    code_verifier;
    unsigned short port{0};
    // Where the browser is sent once the app has the token, or failed to get it.
    std::string    success_url;
    std::string    failure_url;
};

struct CloudAuthorizationResult
{
    bool        ok{false};
    std::string access_token;
    std::string error; // for the log; the page shows its own words
};

struct CloudHttpResult
{
    unsigned    status{0}; // 0 when the request never got an answer
    std::string body;
};

// What signing in needs from the machine.
struct CloudAccountDeps
{
    // Opens the browser on the authorize page and waits for its redirect on
    // the loopback port; `done` is called once, with the token exchange's
    // result. False when the loopback port could not be opened.
    std::function<bool(const CloudAuthorization&, std::function<void(CloudAuthorizationResult)> done)> authorize;
    // Stops waiting; `done` is then not called.
    std::function<void()> cancel_authorize;
    // Called from every poll(), on the owner's thread: lets the machine side
    // finish there what it started (OrcaSlicer's job worker finalizes its
    // jobs on the thread that asks it to).
    std::function<void()> pump;
    // A GET with the token as bearer; `done` is called once.
    std::function<void(const std::string& url, const std::string& token, std::function<void(CloudHttpResult)> done)> get;
    // A POST of a JSON body, with no bearer token; `session` is sent as
    // allauth's X-Session-Token when not empty. `done` is called once.
    std::function<void(const std::string& url, const std::string& body, const std::string& session,
                       std::function<void(CloudHttpResult)> done)>
        post;
    // Revokes a token on the server, best effort: nothing waits for it.
    std::function<void(const std::string& url, const std::string& client_id, const std::string& token)> revoke;
    // A PKCE verifier, its S256 challenge and a state value, fresh each call.
    std::function<void(std::string& verifier, std::string& challenge, std::string& state)> pkce;
};

// The account as JusPrin keeps it on this computer.
struct CloudAccountRecord
{
    std::string token;
    std::string email;
    // Each model the account was last told about, with its wire format.
    std::vector<std::pair<std::string, std::string>> formats;
    // The account's number on the server, which error reports name it by.
    std::string account_id;
    // Each model the server summarises chats on, with the size it does it at
    // (ModelOption::compact_trigger).
    std::vector<std::pair<std::string, unsigned>> compact_triggers;
};

// Where the account is kept, injected so this file never reaches AppConfig.
struct CloudAccountStore
{
    std::function<std::optional<CloudAccountRecord>()> load;
    // Stores a verified account and records the choices that make it the
    // Agent's provider; throws when it could not be written.
    std::function<void(const CloudAccountRecord&)> save;
    // Forgets the stored account; throws when there is none or it could not
    // be written.
    std::function<void()> erase;
};

enum class CloudSignInPhase { Idle, Browser, Email, Checking };

// Where the browser starts: Google's sign-in, which comes back to the server
// and on to the app. Email and password sign-ins stay in the app (start_email
// below); the server's own sign-in page is never shown, on any screen.
enum class CloudBrowserStart { Google };

// The email sign-in, while the phase is Email.
struct CloudEmailStep
{
    // Choose: the person picks a code or types the password. Code: a code
    // was sent and the app waits for it.
    enum class Step { Choose, Code };
    Step        step{Step::Choose};
    std::string email;
    // A code, a password or a request for a code is with the server.
    bool        busy{false};
    // The server's refusal of the last try: "wrong_code", "expired_code"
    // (the code no longer works: it expired or was tried too often),
    // "too_many_codes", "incomplete_address" (the server refused the address
    // the code was asked for), "wrong_password" or "too_many_tries" (passwords).
    // Empty when there is none.
    std::string refusal;
    // A new code went out because the person asked for one.
    bool        code_resent{false};

    bool operator==(const CloudEmailStep& other) const
    {
        return step == other.step && email == other.email && busy == other.busy && refusal == other.refusal &&
               code_resent == other.code_resent;
    }
    bool operator!=(const CloudEmailStep& other) const { return !(*this == other); }
};

struct CloudSignInOutcome
{
    enum class Kind { SignedIn, Expired, Failed };
    Kind            kind{Kind::Failed};
    std::string     email;
    // SignedIn: the agent for the account's default model, idle.
    AgentServicePtr service;
    // Failed: what went wrong.
    AgentError      error;
};

class ICloudSignIn
{
public:
    virtual ~ICloudSignIn() = default;

    virtual CloudSignInPhase phase() const = 0;
    // The page the browser was sent to, while the phase is Browser, for a
    // person whose browser did not open.
    virtual std::string browser_url() const = 0;

    // Opens the browser at `where`. False while a sign-in or check is running;
    // throws when the browser step cannot start.
    virtual bool start(CloudBrowserStart where) = 0;
    // Checks the token already stored: the account's email and model formats
    // are refreshed, or the token turns out to have expired. False when no
    // token is stored or something is already running.
    virtual bool check_stored() = 0;
    virtual void cancel() = 0;
    virtual std::optional<CloudSignInOutcome> poll() = 0;

    // Signing in by email. Each is false when the step does not take it.
    virtual std::optional<CloudEmailStep> email_step() const = 0;
    // From Idle: the address the person typed; nothing is sent yet.
    virtual bool start_email(const std::string& email) = 0;
    // Asks the server to email a code, or a new one from the code step.
    virtual bool send_code() = 0;
    virtual bool submit_code(const std::string& code) = 0;
    virtual bool submit_password(const std::string& password) = 0;

    // A page the sign-in links to, opened in the browser: "terms", "privacy"
    // or "reset_password". Empty for any other name.
    virtual std::string link_url(const std::string& link) const { (void) link; return {}; }

    // The stored account, or nothing when signed out.
    virtual std::optional<CloudAccountRecord> account() const = 0;
    // Forgets the account on this computer and revokes its token. Throws
    // when there was none or it could not be removed.
    virtual void sign_out() = 0;
};

using CloudSignInPtr = std::shared_ptr<ICloudSignIn>;

class CloudSignIn final : public ICloudSignIn
{
public:
    // Builds the agent for a verified account: its token, the model, that
    // model's wire format and the size its chats are summarised at (0 for
    // none).
    using AgentFactory = std::function<AgentServicePtr(const std::string& token, const std::string& model,
                                                       const std::string& format, unsigned compact_trigger)>;

    // `server` is the JusPrin server's base URL, as "https://jusprinv2.obico.io";
    // `gateway` is the provider's request endpoint, whose sibling "models"
    // lists the account's models.
    CloudSignIn(std::string server, std::string gateway, std::string default_model, CloudAccountDeps deps,
                CloudAccountStore store, AgentFactory agents);
    ~CloudSignIn() override;

    CloudSignInPhase                  phase() const override { return m_phase; }
    std::string                       browser_url() const override;
    bool                              start(CloudBrowserStart where) override;
    bool                              check_stored() override;
    void                              cancel() override;
    std::optional<CloudSignInOutcome> poll() override;
    std::optional<CloudEmailStep>     email_step() const override;
    bool                              start_email(const std::string& email) override;
    bool                              submit_code(const std::string& code) override;
    bool                              submit_password(const std::string& password) override;
    bool                              send_code() override;
    std::string                       link_url(const std::string& link) const override;
    std::optional<CloudAccountRecord> account() const override;
    void                              sign_out() override;

private:
    struct Inbox;

    void begin_check(std::string token);
    void ask_server(const std::string& endpoint, const nlohmann::json& body, const std::string& session);
    std::optional<CloudSignInOutcome> answered(CloudHttpResult http);
    void ask_who(std::uint64_t generation);
    void ask_models(std::uint64_t generation);
    std::optional<CloudSignInOutcome> finish_check();
    // Ends the sign-in with an error the person is told; `said` is what the
    // server or the browser answered, for the host's log.
    CloudSignInOutcome failed(const std::string& code, const std::string& message, bool retryable, const std::string& said);
    // A server answer no person decided: back to idle, then thrown for the
    // caller's top handler to report.
    [[noreturn]] void unexpected(const std::string& what);

    std::string                    m_server;
    std::string                    m_gateway;
    std::string                    m_default_model;
    CloudAccountDeps               m_deps;
    CloudAccountStore              m_store;
    AgentFactory                   m_agents;
    std::shared_ptr<Inbox>         m_inbox;
    CloudSignInPhase               m_phase{CloudSignInPhase::Idle};
    std::uint64_t                  m_generation{0};
    CloudAuthorization             m_authorization;
    // The check in progress: the token being checked, and what the server
    // has said so far.
    std::string                    m_token;
    CloudEmailStep                 m_email;
    // allauth's session token between the email steps.
    std::string                    m_session;
    // The auth endpoint the request in flight went to.
    std::string                    m_asked;
    std::optional<CloudHttpResult> m_who;
    std::optional<CloudHttpResult> m_models;
};

// The JusPrin server a token comes from and goes back to, from its gateway
// endpoint: everything before "/ent/".
std::string cloud_server_from_gateway(const std::string& gateway);

// The server's answer to a release it no longer serves: 426 with
// update_required, told in the app's own sentence and language (the server's
// message is English). Every request names the release in its User-Agent
// (Updates::user_agent). Null for any other answer.
std::optional<AgentError> update_required(unsigned status, const std::string& body);

// The app's sentence, in its language, when the server refuses the stored
// JusPrin sign-in (unauthorized): sign in again in Preferences.
std::string sign_in_ended();

// Whose it is when the JusPrin server gives a request no good answer, for a
// request that only succeeds or not (an account page's link, deleting the
// account). No answer (`status` 0) is the person's network: network_error,
// with no message, for the caller's own sentence. 401 is a sign-in that has
// ended, and 426 a release the server no longer serves, each in the app's
// sentence. Any other answer is ours: thrown, with the server's status and
// text.
AgentError account_request_failure(unsigned status, const std::string& body);

} // namespace Slic3r::GUI::JusPrin::Agent
