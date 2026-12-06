#pragma once

// Native side of the typed Agent bridge. The host owns the runtime
// conversation flow, consumes the workspace contract for context, and talks
// to the page only through versioned JSON envelopes handed to a send
// callback. Conversation and timeline state is document-backed: the
// ProjectPersistence document is the durable record, and every mutation goes
// through it, so an explicit project save, a reload, or a crash recovery all
// reconstruct the same state. GUI-free and deterministic: streaming and tool
// execution advance only when the owner calls the pump methods.
//
// The page renders host state and submits typed requests; it never owns an
// editable copy of the conversation or project. Reload reconstruction works
// by re-running the handshake: every hello is answered with the complete
// state.

#include "AgentProtocol.hpp"
#include "AgentService.hpp"
#include "AgentSetup.hpp"
#include "LocalModelSetup.hpp"
#include "ModelCatalog.hpp"
#include "ProviderProfile.hpp"
#include "ProjectPersistence.hpp"
#include "ToolExecutionCoordinator.hpp"
#include "slic3r/GUI/JusPrin/Mcp/McpConfigFile.hpp"
#include "slic3r/GUI/JusPrin/Support/IssueReport.hpp"
#include "slic3r/GUI/JusPrin/Workspace/Workspace.hpp"

#include <nlohmann/json.hpp>

#include <deque>
#include <exception>
#include <stdexcept>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r::GUI::JusPrin::Mcp { class McpRuntime; struct CatalogItem; }

namespace Slic3r::GUI::JusPrin::Agent {

// Where a chat's model choice becomes an agent. The wx side supplies it, from
// the keys setup stored and the providers' own model lists; without one every
// chat uses the agent the host was given.
class IChatModelSource
{
public:
    virtual ~IChatModelSource() = default;
    // Providers with a stored key, in setup's order.
    virtual std::vector<std::string> configured_providers() const = 0;
    // The provider a chat without a choice of its own talks to.
    virtual std::string default_provider() const = 0;
    // The model a chat on this provider starts with: the row's, or for the
    // model on this computer, the one setup checked.
    virtual std::string default_model(const std::string& provider) const
    {
        const ProviderProfile* profile = profile_for(provider);
        return profile ? profile->model : std::string();
    }
    // For the model on this computer, the app that runs it as setup found it
    // ("Ollama", "LM Studio"); empty for every other provider, and when the
    // app could not tell.
    virtual std::string runtime(const std::string& provider) const
    {
        (void) provider;
        return {};
    }
    // A ready agent for this choice, or nullptr when its provider has no key.
    virtual AgentServicePtr make_agent(const ChatModelChoice& choice) = 0;
    // Asks the provider for its models; `done` is called later, once, on the
    // thread the host runs on, and not at all after the source is replaced.
    // `refused` says the provider turned the stored key or sign-in down (401
    // or 403); any other failure says nothing about it. `update_message` is
    // the server's words when it no longer serves this release.
    using ModelsDone =
        std::function<void(bool ok, std::vector<ModelOption> models, bool refused, std::string update_message)>;
    virtual void list_models(const std::string& provider, ModelsDone done) = 0;
    // For an account provider, the wire format the account's model list last
    // gave this model; empty when it gave none, and for other providers.
    virtual std::string model_format(const std::string& provider, const std::string& model) const
    {
        (void) provider;
        (void) model;
        return {};
    }
    // The signed-in account's credits, plan and usage, later, on the host's
    // thread; nothing when no account is signed in or it could not be read.
    // An answer for an account signed out since is never given.
    using AccountDone = std::function<void(std::optional<nlohmann::json> account)>;
    virtual void fetch_account(AccountDone done) { done(std::nullopt); }
    // The HTML the JusPrin server puts in the box on Preferences › Account,
    // later, on the host's thread; nothing when it sends none or could not be
    // asked. Asked with the account's token when one is signed in.
    using AccountBoxDone = std::function<void(std::optional<std::string> html)>;
    virtual void fetch_account_box(AccountBoxDone done) { done(std::nullopt); }
    // Deletes the signed-in account on its server, later, on the host's
    // thread: whether the server says it is gone.
    // Whether the account is gone; when not, why, if the server said
    // (account_request_failure), or "unexpected" for a failure of ours.
    using DeleteAccountDone = std::function<void(bool deleted, std::optional<AgentError> failure)>;
    virtual void delete_account(DeleteAccountDone done) { done(false, std::nullopt); }
};

// A tool call that failed in the app's own work, not by the model's
// mistake. Its error already went to the model; the report of it is sent
// only when the person has automatic reports on, and opens no dialog.
struct ToolCallFailure : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

class AgentHost
{
public:
    using SendFn = std::function<void(const std::string& envelope_json)>;

    AgentHost(Workspace::IWorkspace& workspace,
              ProjectPersistence&    persistence,
              AgentAvailability      availability,
              bool                   dark_appearance,
              AgentServicePtr        agent = {},
              AgentSetupServicePtr   setup = {});
    ~AgentHost();

    AgentHost(const AgentHost&) = delete;
    AgentHost& operator=(const AgentHost&) = delete;

    void set_send(SendFn send);

    // -- Sessions with a subject of their own --------------------------------
    // The host is the project's conversation unless an owner says otherwise.
    // A panel whose conversation is about something else -- the printer panel
    // on Home -- supplies the four things that differ: what the model is told
    // and may call, the turn that opens the conversation, the page messages of
    // its own surface, and the state its surface pins above the thread.

    // Stamped on every request this host makes.
    // A session with tools of its own saves its own presets; in the project
    // chat the person saves one, from the card the Agent's preview proposes.
    // The surface the person opens a project from, for the line a reopened
    // calibration test starts with.
    void set_project_opened_from(std::string project_id, std::string surface)
    {
        m_opened_from_project = std::move(project_id);
        m_opened_from         = std::move(surface);
    }
    // The calibration project just opened (by the app after the popup, or by
    // calibration_generate from the person's own project): it is marked as
    // one, its chat is named for it and opens with the handover line, and,
    // when start is set, the Agent's first turn starts with the calibration
    // skill in force.
    void open_calibration_chat(const CalibrationHandover& handover, bool start);
    void set_session_profile(AgentSessionProfile profile)
    {
        m_session_profile = std::move(profile);
        m_tools.set_saves_need_approval(m_session_profile.tool_names.empty());
    }
    // The model answers next, from the conversation as it stands. A file
    // report supplies its note ID so that its data belongs to this turn;
    // other app-initiated turns have no message of their own.
    void start_turn(const std::string& source_message_id = {});
    // Answers a page message this host does not know. Returning false leaves
    // it to the host, which reports it as a type outside the protocol.
    using PageMessageHandler = std::function<bool(const std::string& type, const nlohmann::json& payload)>;
    void set_page_message_handler(PageMessageHandler handler) { m_page_message_handler = std::move(handler); }
    // Reports an error the page's own code did not catch (report_error):
    // the web view that shows the page sets it.
    using PageErrorHandler = std::function<void(const std::string& error, const std::string& where, const std::string& event)>;
    void set_page_error_handler(PageErrorHandler handler) { m_page_error_handler = std::move(handler); }
    // Told each step the next error report should list (SentryClient's
    // breadcrumbs): "page" and each message's type as it comes in, "tool"
    // and a call's tool and outcome as it ends. Never a payload.
    using StepListener = std::function<void(const char* category, const std::string& step)>;
    void set_step_listener(StepListener listener) { m_step_listener = std::move(listener); }
    // Reports an unexpected failure that stopped a request this host runs
    // from its pumps (an AI reply or title, a key check), or a
    // ToolCallFailure: what the app was doing and the failure as it reached
    // the top. The web view that shows the page sets it. Without one, the
    // failure leaves the pump unchanged.
    using UnexpectedErrorHandler = std::function<void(const std::string& doing, std::exception_ptr error)>;
    void set_unexpected_error_handler(UnexpectedErrorHandler handler) { m_unexpected_error_handler = std::move(handler); }
    const UnexpectedErrorHandler& unexpected_error_handler() const { return m_unexpected_error_handler; }
    // Carried in every `state` snapshot as `session`, so a page that reloads
    // is told what its surface shows without asking the subject itself.
    void set_session_state_provider(std::function<nlohmann::json()> provider)
    {
        m_session_state_provider = std::move(provider);
    }
    // Shell navigation is transient view state. It travels with a full state
    // snapshot so a WebView reload can restore the correct Back action.
    void set_navigation_state_provider(std::function<nlohmann::json()> provider)
    {
        m_navigation_state_provider = std::move(provider);
    }
    void set_restore_points_provider(std::function<nlohmann::json()> provider)
    {
        m_restore_points_provider = std::move(provider);
    }
    void refresh_page_state() { send_state(); }
    // Decodes an image attachment's raw bytes into a small thumbnail data
    // URL, for the composer/thread preview only -- the model still gets the
    // untouched original, read separately for its own context. Empty (the
    // default, and what every GUI-free test leaves it) means no preview:
    // decoding an arbitrary image needs wx, which this host's own build
    // does not link, so the real app wires this after construction and the
    // tests wire a fake.
    using ImageThumbnailFn = std::function<std::string(const std::string& bytes)>;
    void set_image_thumbnail_maker(ImageThumbnailFn maker) { m_image_thumbnail_maker = std::move(maker); }
    // Shrinks an attached image before the model is sent it: the new mime
    // type and bytes, or nothing to send the original. Injected for the same
    // reason as the thumbnail maker: it needs wx to decode.
    using ImageForModelFn = std::function<std::optional<std::pair<std::string, std::string>>(const std::string& bytes)>;
    void set_image_for_model(ImageForModelFn shrink) { m_image_for_model = std::move(shrink); }
    // Sends one envelope of a type this protocol declares. The subject uses
    // it to push its own state between snapshots.
    void send_page_envelope(const std::string& type, const nlohmann::json& payload);
    // Reads the signed-in account's credits and plan again, and a model list
    // that failed, as the page's refresh_account does: each time the window
    // showing this page comes on screen, since they change where the app
    // cannot see.
    void refresh_account();
    // Runs the session's own tools inside the coordinator's state machine.
    // Anything it leaves unhandled stays with the host.
    void set_session_tool_executor(ToolExecutionCoordinator::ExtensionExecutor executor)
    {
        m_session_tool_executor = std::move(executor);
    }
    // Checks a call to the session's own tools before it runs.
    void set_session_tool_preflight(ToolExecutionCoordinator::ExtensionPreflight preflight);
    // What the model reads back for a call to the session's own tools, in
    // place of the host's envelope; nullopt keeps the host's.
    using ToolOutputFormatter = std::function<std::optional<nlohmann::json>(const ToolActivity& activity)>;
    void set_session_tool_output(ToolOutputFormatter formatter) { m_session_tool_output = std::move(formatter); }
    // The skill a session's own subject has added to the conversation, if
    // any, and the tools that come with it. Asked for every request and every
    // tool result; the skill stays once it is sent (AgentSkillUse::stays).
    void set_session_skill(std::function<std::optional<SessionSkill>()> skill) { m_session_skill = std::move(skill); }
    // What a session's page states as the facts of the moment, such as the
    // printer a chat is about. Kept out of the system prompt, which a change
    // would make the whole prompt cache miss: the model reads them as an app
    // message, sent again with a request or tool result once they change.
    void set_session_facts(std::function<std::string()> facts) { m_session_facts = std::move(facts); }
    // Appends a message the agent is shown as having said, without asking the
    // model for it: a panel whose opening line is always the same. The model
    // reads it as an app note on the next request. Returns its id so the
    // owner can anchor what it draws underneath.
    std::string post_assistant_message(const std::string& text);

    // Invoked after every successful hello handshake (initial load and every
    // reload); the owner uses it to cancel its connection deadline.
    void set_handshake_listener(std::function<void()> listener) { m_handshake_listener = std::move(listener); }
    // A completed, failed, or stopped reply is a document durability boundary.
    void set_turn_boundary_callback(std::function<void()> callback) { m_turn_boundary_callback = std::move(callback); }
    // Managed projects supply native model-version operations. Temporary
    // printer conversations intentionally leave these unset. Pinning, saving
    // and restoring throw the save's own error when they fail.
    void set_chat_checkpoint_callbacks(std::function<std::string()> pin_current,
                                       std::function<std::string()> current_version,
                                       std::function<bool(const std::string&)> version_exists,
                                       std::function<void()> save_document,
                                       std::function<void(const std::string&, const std::string&)> restore)
    {
        m_pin_chat_version = std::move(pin_current);
        m_current_chat_version = std::move(current_version);
        m_chat_version_exists = std::move(version_exists);
        m_save_chat_document = std::move(save_document);
        m_restore_chat_version = std::move(restore);
    }
    // Saves the active chat's checkpoint. False, saving nothing, while a
    // reply, tool or queued message runs; a failed save throws.
    bool checkpoint_active_chat();

    // Call when the page starts (re)loading; the host requires a new
    // handshake before any other message and pauses stream delivery until the
    // page reconnects. Conversation state is unaffected.
    void reset_page();

    // One JSON envelope from the page.
    void on_page_message(const std::string& envelope_json);

    void set_appearance(bool dark);
    void set_availability(AgentAvailability availability);
    // Installs the AI service. One that comes while a reply is running waits
    // for the reply to end, so the next message uses it.
    void set_agent(AgentServicePtr agent, AgentAvailability availability);
    // Lets each chat choose its provider, model and thinking level: the
    // composer's pickers, switchable between any two turns. The choice is
    // kept with the chat; each turn is started on an agent built for it.
    void set_chat_model_source(std::shared_ptr<IChatModelSource> source);
    // The file that keeps this computer's chat titles by the name the gateway
    // knows each chat by. The gateway never sees a title, so Account's usage
    // table names a chat from here. Every window and project shares the one
    // file; without it, no titles are kept.
    void set_chat_titles_file(std::string path) { m_chat_titles_file = std::move(path); }
    // Asks the page a Confirmation question (Protocol::kConfirm); held until
    // the page is connected. A reload drops a question on screen; the person
    // asks again.
    struct Confirmation
    {
        std::string request_id, title, body, confirm, cancel;
    };
    void ask_confirmation(const Confirmation& question);

    bool              handshake_complete() const { return m_handshake; }
    bool              stream_active() const { return m_stream.has_value(); }
    AgentAvailability availability() const { return m_availability; }

    // Emits the next assistant delta (or the terminal event) when a stream is
    // active and the page is connected. The owner paces this from a timer;
    // tests call it directly.
    void pump_stream();

    // Advances native execution while the page is connected or MCP is enabled,
    // drains the MCP mailbox, and gives dirty state its throttled flush.
    void pump_tools();

    // Releases a finished credential check. A verified credential is
    // persisted and its already-connected service installed here, so setup
    // succeeding and the Agent becoming available are one step.
    void pump_setup();

    ToolExecutionCoordinator&       tools() { return m_tools; }
    const ToolExecutionCoordinator& tools() const { return m_tools; }
    ProjectPersistence&             persistence() { return m_persistence; }
    // Opt-in local adapter; its lifetime is independent of the page handshake.
    void start_mcp(const std::string& discovery_path);
    // Where the facts a person states about their printers are kept: app
    // data, not the project. Without it the tools that read or write them say
    // the operation is unavailable.
    void set_printer_facts_path(std::string path) { m_product_state.set_facts_path(std::move(path)); }
    const Mcp::McpRuntime* mcp() const { return m_mcp.get(); }

    struct McpConnectSettings
    {
        std::string helper_path;
        std::string launcher_path;
        std::vector<std::string> launch_arguments;
        std::string startup_error;
        std::filesystem::path home;
        std::filesystem::path config_home;
        bool windows{false};
        // An AI tool was connected here, or an MCP client called a tool.
        std::function<void()> connected;
    };
    using McpCliDone = std::function<void(bool success, std::string diagnostic)>;
    using McpCliRunner = std::function<void(const std::vector<std::string>& arguments, McpCliDone done)>;
    void configure_mcp_connect(McpConnectSettings settings);
    // Offers the connections `other` offers: the same helper and the same
    // discovery file, for a host that runs no MCP server of its own (the
    // Preferences window's).
    void share_mcp_connect(const AgentHost& other)
    {
        m_mcp_connect        = other.m_mcp_connect;
        m_mcp_discovery_path = other.m_mcp_discovery_path;
    }
    void set_mcp_cli_runner(McpCliRunner runner);
    // Whether a reply is running in another host's chat, for a host that has
    // no chat of its own (the Preferences window's): deleting the account
    // waits for that reply as it waits for this host's own.
    void set_reply_running_elsewhere(std::function<bool()> running) { m_reply_running_elsewhere = std::move(running); }
    // Reveals one file in the desktop's file manager. The host stays GUI-free,
    // so the wx side supplies the implementation the way it does the CLI
    // runner above.
    using RevealPathFn = std::function<void(const std::string& path)>;
    void set_reveal_path_handler(RevealPathFn reveal);
    // Opens one web page in the desktop's browser: Google's sign-in again, or
    // a page the sign-in links to. GUI-free like the reveal handler.
    using OpenUrlFn = std::function<void(const std::string& url)>;
    void set_url_opener(OpenUrlFn open);
    // How issue_report_open opens a GitHub issue from this host's chat: the
    // app's facts for it, and a browser that says whether it opened. A session
    // with a subject of its own, such as the printer chat, answers the tool
    // itself. GUI-free like the reveal handler.
    struct IssuePage
    {
        std::function<IssueContext()>                   context;
        std::function<bool(const std::string& url)>     open;
    };
    void set_issue_page(IssuePage page) { m_issue_page = std::move(page); }
    // Shows the desktop's file dialog for one kind of attachment and calls
    // `done` with the chosen paths (UTF-8), empty when the person cancels.
    // GUI-free like the reveal handler: the wx side supplies the dialog.
    struct FilePickerRequest
    {
        std::string              description; // e.g. "Photo or image"
        std::vector<std::string> extensions;  // lower case, without the dot
    };
    using FilePickerFn = std::function<void(const FilePickerRequest& request,
                                            std::function<void(std::vector<std::string> paths)> done)>;
    void set_file_picker(FilePickerFn picker);
    // A file let go on the page at (x, y) in page pixels, which the web view
    // did not open. The page decides whether it landed on the message box
    // (file_dropped); only the latest drop can still be attached.
    void offer_dropped_file(const std::string& path, double x, double y);

    // The active conversation's messages, straight from the document.
    std::vector<ConversationMessage> conversation() const;

    // Appends one host-authored note to the active conversation: a short
    // factual line about something the shell just changed. It is durable like
    // any message, renders without a bubble, and starts no reply; the model
    // reads it as history on the next turn. `swatch`, when given, is a colour
    // ("#RRGGBB") the line leads with -- the filament a change landed on.
    // `for_model`, when given, is what the model reads in place of `text`:
    // the English of a line shown in the person's language. Returns the
    // note's ID.
    std::string post_note(const std::string& text, const std::string& swatch = {}, const std::string& for_model = {});

    // Says in the active chat that Revert to here put the model and settings
    // back to an earlier version, which the chat itself does not show.
    void note_project_reverted();

    // Shows a chat of the open project and scrolls it to one of its items,
    // such as the marker where a G-code went out. False when the project has
    // no such chat any more.
    bool reveal_item(const std::string& conversation_id, const std::string& item_id);

    // A file the person opened or imported has finished loading. The report
    // joins the conversation as a note the model reads and the page does not
    // draw, and the Agent speaks first about it. When the Agent can't, the
    // page draws the report's messages as a card instead. A reopened project
    // that brought its conversation back is spoken about only when OrcaSlicer
    // said something while loading it.
    void on_file_loaded(const Workspace::LoadReport& report);
    // A calibration test the Agent generated: its project's chat opens with
    // the app's note of what OrcaSlicer made, and the Agent speaks first.
    // calibration_generate's test, made or not: the project's record, and
    // the handover turn of a project the tool opened.
    void on_calibration_finished(bool made, bool by_agent);
    // The receipt for a preset the person saved from a proposal, and the
    // Agent's turn that follows it.
    void on_proposal_saved(const std::string& apply_action_id);
    // A calibration test reopened without its steps (board 7): the app's
    // line, and the Agent's turn that offers to make it again.
    void tell_reopened_test();

    // A message the person sends by pressing a button outside the page (the
    // print-issue bubble on the canvas): the same durable user message a typed
    // one becomes, answered by the same reply path, with `context_json`
    // attached for the model. Unlike a typed message it leaves the composer's
    // draft alone. `client_message_id` makes a repeated press one message.
    // On Refused, `refusal` is the same code the page's own send would get.
    enum class SubmitResult : std::uint8_t { Started, Queued, Duplicate, Refused };
    SubmitResult submit_issue_message(const std::string& client_message_id, const std::string& text,
                                      const std::string& context_json, std::string* refusal = nullptr);
    // A reply is being written or a tool is running.
    bool busy() const { return agent_busy(); }

    // Work the application runs outside the chat: a slice, an arrange, an
    // export. An entry is saved with the project at the place in the timeline
    // where the work started, shown with its progress while it runs, and
    // completed in place. `begin_work` returns the id the other calls take.
    std::string begin_work(const std::string& kind, const std::string& title, bool cancellable);
    // `total` zero means the amount is not known.
    void        update_work(const std::string& id, int current, int total, const std::string& detail = {});
    // `state` is done, cancelled or failed. Unknown ids are ignored: the
    // project that owned the entry may have been replaced meanwhile.
    void        finish_work(const std::string& id, const std::string& state, const std::string& detail = {});
    // A failed entry the model should answer: what OrcaSlicer or a printer
    // said went wrong. The model reads the entry's title and detail as a
    // note in the entry's conversation and replies to it.
    void        tell_failed_work(const std::string& id);
    // A send that failed in OrcaSlicer's send window, with the words the
    // window showed the person. The model reads them as a note in the active
    // conversation, which the page does not draw, and replies to it.
    void        tell_failed_send(const std::string& words);
    // The page's cancel button on a running entry.
    void        set_work_cancel_handler(std::function<void(const std::string& id)> handler) { m_work_cancel = std::move(handler); }

    // Diagnostics for the internal-connection error surface.
    std::uint64_t messages_sent() const { return m_messages_sent; }
    std::uint64_t messages_received() const { return m_messages_received; }

private:
    struct ActiveStream
    {
        std::string         conversation_id;
        ConversationMessage message; // authoritative in-progress copy
        int                 next_seq{0};
    };

    struct PendingToolContinuation
    {
        std::string call_id;
        std::string conversation_id;
        std::string user_message_id;
    };

    void send_envelope(const char* type, const std::string& payload_json, const std::string& correlation_id = {});
    // An error the page is told about in a `type` message, as the page reads
    // it. Every such error passes here, so the log keeps each one with what
    // the other side said (AGENTS.md, Error handling).
    nlohmann::json told(const char* type, const AgentError& error) const;
    void send_bridge_error(const std::string& code, const std::string& message, const std::string& correlation_id = {});
    void send_state(const std::string& correlation_id = {});
    void send_context();
    void send_conversations();

    // Reads one page envelope and routes it. Split from on_page_message so a
    // fault anywhere in reading or handling a message is caught in one place,
    // with that message's own type and id still in hand.
    void dispatch_page_message(const std::string& envelope_json, std::string& type, std::string& envelope_id);

    void handle_hello(const std::string& envelope_id, const std::string& payload_json);
    void handle_user_message(const std::string& envelope_id, const std::string& payload_json);
    // Why no user message can be taken now, whoever sends it.
    std::optional<AgentError> user_message_refusal() const;
    // Makes `message` the next user message of the active chat and starts its
    // reply, or queues it behind the one being written. Returns whether the
    // reply started.
    bool accept_user_message(ConversationMessage message, const std::string& correlation_id, bool from_composer);
    void handle_stop(const std::string& payload_json);
    // Ends the running reply now, in that state: the person's Stop, or the host's own.
    void end_stream(MessageState state, const char* envelope);
    void handle_retry(const std::string& envelope_id, const std::string& payload_json);
    void handle_tool_cancel(const std::string& envelope_id, const std::string& payload_json);
    void handle_save_proposal(const std::string& envelope_id, const std::string& payload_json);
    void handle_undo_receipt(const std::string& envelope_id, const std::string& payload_json);
    void handle_work_cancel(const std::string& envelope_id, const std::string& payload_json);
    void send_work(const WorkEntry& work);

    // What is known about a running entry and is not saved.
    struct LiveWork
    {
        int         current{0}, total{0};
        std::string detail;
        bool        cancellable{false};
    };
    std::map<std::string, LiveWork>              m_live_work;
    std::function<void(const std::string& id)>   m_work_cancel;
    void handle_create_conversation(const std::string& envelope_id, const std::string& payload_json);
    void handle_switch_conversation(const std::string& envelope_id, const std::string& payload_json);
    void handle_restore_conversation(const std::string& envelope_id, const std::string& payload_json);
    void handle_rename_conversation(const std::string& envelope_id, const std::string& payload_json);
    void handle_delete_conversation(const std::string& envelope_id, const std::string& payload_json);
    void handle_draft_update(const std::string& payload_json);
    void handle_attach_file(const std::string& envelope_id, const std::string& payload_json);
    void handle_pick_attachment(const std::string& envelope_id, const std::string& payload_json);
    void handle_attach_dropped_file(const std::string& envelope_id, const std::string& payload_json);
    // Reads one file the person chose or dropped and stages it, or records
    // why it could not be.
    void attach_file_from_disk(const std::string& path, const std::string& source, const std::string& correlation_id);
    void handle_set_chat_model(const std::string& envelope_id, const std::string& payload_json);
    // The active chat's choice, or the default provider's default model.
    ChatModelChoice chat_model_choice(const std::string& conversation_id) const;
    ChatModelChoice default_chat_model() const;
    // What the agent the host was handed (by its owner or by setup) runs:
    // the default choice. Nothing without a source or an agent.
    std::optional<ChatModelChoice> installed_agent_choice() const;
    nlohmann::json  chat_model_json(const std::string& conversation_id) const;
    // Fetches the lists not yet held, then sends what is known.
    void request_model_lists();
    void send_model_catalog();
    void request_account();
    void send_account();
    void request_account_box();
    void remember_chat_titles();
    nlohmann::json usage_chat_titles() const;
    bool person_started(const ConversationMessage& assistant) const;
    bool person_talked_before(const std::string& conversation_id, const std::string& in_reply_to) const;
    ChatModelChoice app_turn_model(const ChatModelChoice& chat) const;
    // What a chat that has no model of its own is on.
    ChatModelChoice new_chat_model() const;
    void send_active_chat_model();
    bool model_reads_pictures(const ChatModelChoice& choice) const;
    // The message's words, once it is back in the message box.
    std::string return_message_to_composer(const std::string& conversation_id, const std::string& message_id);
    // Puts m_agent on the chat's choice before a turn; false when that
    // provider has no key (the turn then fails with a reason).
    bool use_chat_model(const std::string& conversation_id, const ConversationMessage& assistant, bool by_person);
    // Checks and stores one file's contents on a staged record, then records
    // it and tells the page. Shared by files the page read and files the
    // native picker chose, so both are judged by the same rules.
    void store_file_attachment(AttachmentRecord record, const std::string& bytes, const std::string& correlation_id);
    void handle_remove_attachment(const std::string& envelope_id, const std::string& payload_json);
    void handle_setup_check_key(const std::string& envelope_id, const std::string& payload_json);
    void handle_setup_cancel();
    void handle_delete_account(const std::string& envelope_id);
    // Removes a stored key and puts the agent on the keys still stored;
    // throws when setup could not remove it.
    void remove_saved_key(const std::string& provider);
    void handle_setup_remove_key(const std::string& envelope_id, const std::string& payload_json);
    // Setting up a model on this computer (local_model capability).
    LocalModelSetup& local_setup() const;
    void handle_local_find(const std::string& envelope_id, const std::string& payload_json);
    void handle_local_check(const std::string& envelope_id, const std::string& payload_json);
    void handle_local_cancel();
    void handle_local_remove(const std::string& envelope_id);
    void send_local_status(const std::string& phase, const std::string& correlation_id = {}, nlohmann::json details = {});
    // pump_setup's local model setup, below its top handler.
    void pump_local_setup();
    // Puts the agent on what chats without a choice start with, as a launch
    // would; with nothing set up, the dock is back to being unconfigured.
    void install_default_agent();
    void handle_account_sign_in(const std::string& envelope_id, bool stored);
    void handle_account_cancel();
    // The email sign-in's steps and the sign-in's links (account_email capability).
    void handle_account_email(const std::string& envelope_id, const std::string& payload_json);
    void handle_account_email_step(const std::string& type, const std::string& payload_json);
    void handle_account_open_link(const std::string& type, const std::string& payload_json);
    void pump_account();
    void send_account_status(const std::string& phase, const std::string& correlation_id = {},
                             const std::optional<AgentError>& error = std::nullopt, bool expired = false);
    // The stored keys as setup_keys describes them; nothing before the
    // handshake or without a setup service.
    void send_setup_keys(const std::string& correlation_id = {});
    // The provider refused the key the current agent was built from.
    void note_key_rejected();
    // The provider refused this provider's stored key or sign-in.
    void reject_saved_key(const std::string& provider);
    void handle_mcp_catalog(const std::string& envelope_id);
    void handle_settings_catalog(const std::string& envelope_id);
    void handle_settings_action(const std::string& envelope_id, const std::string& payload_json);
    void handle_mcp_preview(const std::string& envelope_id, const std::string& payload_json);
    void handle_mcp_connect(const std::string& envelope_id, const std::string& payload_json);
    void handle_reveal_path(const std::string& envelope_id, const std::string& payload_json);
    // The catalog as the connect settings currently describe it. Every MCP
    // handler resolves a tool id through this, so none of them takes a path
    // from the page.
    std::vector<Mcp::CatalogItem> mcp_catalog_items() const;
    void send_mcp_status(const std::string& phase, const std::string& tool_id, const std::string& correlation_id = {},
                         const std::string& backup = {}, const std::optional<AgentError>& error = std::nullopt,
                         const std::string& diagnostic = {});
    void send_setup_status(const std::string&               phase,
                           const std::string&               correlation_id = {},
                           std::optional<int>               elapsed_ms     = std::nullopt,
                           const std::optional<AgentError>& error          = std::nullopt);
    void send_attachment_updated(const AttachmentRecord& record, const std::string& correlation_id = {});
    std::string attachment_preview_data_url(const AttachmentRecord& record) const;
    void send_tool_activity(const ToolActivity& activity, const std::string& correlation_id = {});
    void on_document_replaced();

    std::optional<ConversationMessage> find_stored_message(const std::string& id, std::string* conversation_id = nullptr) const;
    void begin_reply(const std::string& user_message_id);
    void begin_stream(ConversationMessage assistant, const std::string& conversation_id);
    AgentRequest make_agent_request(const ConversationMessage& assistant, const std::string& conversation_id,
                                    ChatRecord record) const;
    // Reads the text of the record's pictures and PDFs from their blobs. A
    // missing blob is an error: the chat could only send it empty.
    void load_record_text(ChatRecord& record) const;
    // The page's skill for `trigger`, as one request gets it now, or nothing
    // when the page sent none for it or the conversation has no workspace.
    std::optional<AgentSkillUse> fire_skill(const std::string& trigger, const std::string& conversation_id,
                                            const Workspace::WorkspaceSnapshot& workspace) const;
    // The skill the session's own subject has in force, as a request gets it.
    std::optional<AgentSkillUse> session_skill() const;
    // The session's facts as a request gets them, when there are any.
    std::optional<AgentSkillUse> session_facts() const;
    // The slice-failed skill, when `workspace` shows a plate whose slice
    // failed and no request has carried that failure yet. Fired once a failure.
    std::optional<AgentSkillUse> fire_on_new_slice_failure(const std::string& conversation_id,
                                                           const Workspace::WorkspaceSnapshot& workspace) const;
    // The print-issues skill, when `workspace` shows a plate whose slice
    // warned about something no request has carried yet, or when `chip` (a
    // message from a print-issue chip). Fired once per new set of warnings:
    // either way, the warnings in `workspace` count as told.
    std::optional<AgentSkillUse> fire_print_issues(const std::string& conversation_id,
                                                   const Workspace::WorkspaceSnapshot& workspace, bool chip) const;
    // A purpose is recorded once the chat has a setup title or an intent
    // field has an answer; a question asked and not answered is none.
    bool purpose_recorded(const std::string& conversation_id) const;
    // Whether the setup in force differs from the one the model was last
    // asked to check against the recorded purpose (ProjectStateDocument::
    // purpose_setup); false with no purpose or nothing checked yet.
    bool setup_unchecked(const std::string& conversation_id, const Workspace::WorkspaceSnapshot& workspace) const;
    // The model is asked to check the setup in force now: later changes are
    // measured from it.
    void mark_setup_checked(const Workspace::WorkspaceSnapshot& workspace);
    void handle_skills(const std::string& envelope_id, const std::string& payload_json);
    ToolExecutionCoordinator::ExtensionResult read_skill(const ToolActivity& activity) const;
    ToolExecutionCoordinator::ExtensionResult open_issue(const ToolActivity& activity) const;
    void complete_stream();
    void fail_stream(AgentError error);
    void handle_agent_tool_call(AgentToolCall call);
    void continue_after_tool(const ToolActivity& activity);
    void begin_tool_followup(const PendingToolContinuation& continuation);
    void start_next_queued_reply();
    void refresh_workspace_identity() const;
    bool agent_busy() const;
    bool transition_busy() const;
    void start_conversation_title(const std::string& conversation_id);
    void cancel_conversation_title();
    void pump_conversation_title();
    // pump_stream's work, below its top handler.
    void pump_agent();
    // pump_setup's key check, below its top handler.
    void pump_key_check();

    Workspace::IWorkspace&           m_workspace;
    // The intent and plan tools' owner: the project document, written through
    // the same persistence that carries conversations, so they travel in the
    // archive and are healed and copied forward with everything else.
    class DocumentProductState final : public IProductState
    {
    public:
        explicit DocumentProductState(ProjectPersistence& persistence) : m_persistence(persistence) {}

        std::optional<std::string> setup_title(const std::string& message_id) const override
        {
            const std::string conversation_id = m_persistence.document().conversation_of_message(message_id);
            if (conversation_id.empty())
                return std::nullopt;
            return m_persistence.document().setup_intent(conversation_id);
        }
        bool set_setup_title(const std::string& message_id, const std::string& title) override
        {
            const std::string conversation_id = m_persistence.document().conversation_of_message(message_id);
            if (conversation_id.empty() || !m_persistence.document().set_setup_intent(conversation_id, title))
                return false;
            return true;
        }
        nlohmann::json purpose_setup() const override { return m_persistence.document().purpose_setup(); }
        void           set_purpose_setup(nlohmann::json setup) override
        {
            m_persistence.document().set_purpose_setup(std::move(setup));
        }
        PlanRecord plan() const override { return m_persistence.document().plan(); }
        PlanRecord set_plan(PlanRecord record) override
        {
            auto stored = m_persistence.document().set_plan(std::move(record), m_persistence.timestamp());
            return stored;
        }
        std::vector<Workspace::RegionRecord> regions() const override { return m_persistence.document().regions(); }
        std::vector<Workspace::RegionRecord> set_regions(std::vector<Workspace::RegionRecord> records) override
        {
            auto stored = m_persistence.document().set_regions(std::move(records), m_persistence.timestamp());
            return stored;
        }
        bool has_printer_facts() const override { return !m_facts_path.empty(); }
        std::vector<Workspace::PrinterFact> printer_facts(const std::string& printer) const override
        {
            return facts()->current(printer);
        }
        std::vector<Workspace::PrinterFact> confirm_printer_facts(
            const std::string& printer, const std::vector<Workspace::FactConfirmation>& confirmations) override
        {
            return facts()->confirm(printer, confirmations);
        }
        void set_facts_path(std::string path) { m_facts_path = std::move(path); }

    private:
        // Opened on first use, so a host that never touches printer facts
        // never reads the file.
        Workspace::PrinterFactsStore* facts() const;

        ProjectPersistence&                                   m_persistence;
        std::string                                           m_facts_path;
        mutable std::unique_ptr<Workspace::PrinterFactsStore> m_facts;
    };

    ProjectPersistence&              m_persistence;
    DocumentProductState             m_product_state;
    ToolExecutionCoordinator         m_tools;
    ToolActivitySubscription         m_tool_activity_subscription;
    std::unique_ptr<Mcp::McpRuntime>   m_mcp;
    AgentServicePtr                  m_agent;
    struct WaitingAgent
    {
        AgentServicePtr   agent;
        AgentAvailability availability;
    };
    std::optional<WaitingAgent>      m_waiting_agent;
    AgentSetupServicePtr             m_setup;
    Workspace::WorkspaceSubscription m_workspace_subscription;

    SendFn                m_send;
    std::function<void()> m_handshake_listener;
    std::function<void()> m_turn_boundary_callback;
    std::function<std::string()> m_pin_chat_version;
    std::function<std::string()> m_current_chat_version;
    std::function<bool(const std::string&)> m_chat_version_exists;
    std::function<void()> m_save_chat_document;
    std::function<void(const std::string&, const std::string&)> m_restore_chat_version;
    bool m_chat_transition_blocked{false};

    // The project chat's instructions arrive from its page with
    // project_instructions; until then, an app-started turn waits in
    // m_queued_user_message_ids.
    AgentSessionProfile             m_session_profile;
    // The project skills, written by the page (AgentUI/src/skills) and sent
    // with the skills message, sorted by name, at most one for each trigger.
    // Until they arrive a project turn waits, as it does for the instructions.
    std::vector<AgentSkill>         m_skills;
    bool                            m_skills_received{false};
    // The slice failures (Workspace::SliceFailure::sequence) a request has
    // already carried with the slice-failed skill.
    mutable std::set<std::uint64_t> m_slice_failures_told;
    // The slice warnings (Workspace::SliceWarnings::sequence) a request has
    // already carried with the print-issues skill.
    mutable std::set<std::uint64_t> m_slice_warnings_told;
    // Load reports of projects the Agent opened, posted to the opened
    // project's chat on the next timer tick, once its document is in place.
    std::deque<Workspace::LoadReport> m_agent_opened_reports;
    // The same for calibration tests the Agent generated, by their summary.
    // The handover note of a calibration project calibration_generate
    // opened, whose turn starts once the test is made.
    std::string                     m_handover_turn;
    // Saves the person approved that succeeded, by the apply's action id,
    // receipted on the next timer tick, outside the coordinator's callback.
    std::deque<std::string>         m_saved_proposals;
    // A project's document came in; the next tick checks whether it is a
    // calibration test that lost its steps.
    bool                            m_check_reopened_test{false};
    // Where the person opened a project from ("Home"), said by the surface
    // that opens it, and that project's id. An open replaces the document
    // more than once on its way, so only the opened project's own document
    // uses it, once.
    std::string                     m_opened_from_project;
    std::string                     m_opened_from;
    // Runs the chat's slice_start began that have ended, by that call's
    // action id, told on a timer tick once the turn that started them has
    // ended (slice_ended). A tool result the model reads before then carries
    // the outcome, and drops them.
    std::deque<std::string>         m_ended_slices;
    // False while the turn that started the run goes on: ask again later.
    bool slice_ended(const std::string& action_id);
    PageMessageHandler              m_page_message_handler;
    PageErrorHandler                m_page_error_handler;
    StepListener                    m_step_listener;
    UnexpectedErrorHandler          m_unexpected_error_handler;
    std::function<nlohmann::json()> m_restore_points_provider;
    ToolExecutionCoordinator::ExtensionExecutor m_session_tool_executor;
    ToolOutputFormatter             m_session_tool_output;
    std::function<std::optional<SessionSkill>()> m_session_skill;
    std::function<std::string()>    m_session_facts;
    std::function<nlohmann::json()> m_session_state_provider;
    std::function<nlohmann::json()> m_navigation_state_provider;
    ImageThumbnailFn                m_image_thumbnail_maker;
    ImageForModelFn                 m_image_for_model;
    AgentAvailability m_availability{AgentAvailability::Ready};
    bool              m_dark{false};
    bool              m_handshake{false};
    std::string       m_held_confirmation; // a kConfirm payload asked before the handshake

    std::optional<ActiveStream> m_stream;
    struct PendingTitle { std::string conversation_id; std::string text; };
    std::optional<PendingTitle> m_title;
    // The credentials of the check currently in flight, kept so a verified
    // key can be persisted without the page re-sending the secret.
    std::optional<SetupCredentials> m_setup_pending;
    // Providers that refused their stored key in this session, each with the
    // hint of the key refused: a key replaced since, here or in another
    // window, no longer matches and is not reported as refused.
    std::map<std::string, std::string> m_rejected_keys;
    McpConnectSettings              m_mcp_connect;
    McpCliRunner                    m_mcp_cli;
    std::function<bool()>           m_reply_running_elsewhere;
    RevealPathFn                    m_reveal_path;
    OpenUrlFn                       m_open_url;
    IssuePage                       m_issue_page;
    // Per-chat models: the source, the choice the current m_agent was built
    // for (none for the agent the host was handed), and each configured
    // provider's list as it arrives.
    struct ProviderModels
    {
        enum class State { Loading, Ready, Failed } state{State::Loading};
        std::vector<ModelOption> models;
        std::string              update_message;
    };
    std::shared_ptr<IChatModelSource>       m_model_source;
    std::optional<ChatModelChoice>          m_agent_choice;
    std::map<std::string, ProviderModels>   m_models;
    std::optional<nlohmann::json>           m_account;
    unsigned                                m_account_box_request{0};
    std::string                             m_chat_titles_file;
    // What this host last wrote there, so an unchanged list costs no write.
    std::map<std::string, std::string>      m_chat_titles_kept;
    FilePickerFn                    m_file_picker;
    // The last file offered by offer_dropped_file, until the page answers.
    std::string                     m_dropped_file_id;
    std::string                     m_dropped_file_path;
    unsigned                        m_dropped_file_count{0};
    std::string                     m_mcp_discovery_path;
    std::string                     m_mcp_edit_tool;
    std::optional<Mcp::ConfigEdit>  m_mcp_edit;
    bool                            m_mcp_busy{false};
    std::deque<std::string>     m_queued_user_message_ids;
    std::map<std::string, PendingToolContinuation> m_tool_continuations;

    std::uint64_t m_next_envelope_id{1};
    std::uint64_t m_messages_sent{0};
    std::uint64_t m_messages_received{0};

    mutable std::uint64_t m_last_session{0};
    mutable std::uint64_t m_last_revision{0};
};

} // namespace Slic3r::GUI::JusPrin::Agent
