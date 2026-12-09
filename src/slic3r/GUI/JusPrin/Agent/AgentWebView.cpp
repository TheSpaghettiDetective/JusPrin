#include "AgentWebView.hpp"

#include "AgentConfiguration.hpp"
#include "AgentHost.hpp"
#include "ImageThumbnail.hpp"
#include "ProjectPersistence.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/GUI/JusPrin/Shell/DroppedFileUrl.hpp"
#include "slic3r/GUI/JusPrin/Support/ErrorReport.hpp"
#include "slic3r/GUI/JusPrin/Support/PageLanguage.hpp"
#include "slic3r/GUI/JusPrin/Support/PageScheme.hpp"
#include "slic3r/GUI/JusPrin/Support/SentryClient.hpp"
#include "slic3r/GUI/JusPrin/Support/Translate.hpp"
#include "slic3r/GUI/JusPrin/Shell/McpSetupCommand.hpp"
#include "slic3r/GUI/JusPrin/Shell/ShellRecipes.hpp"
#include "slic3r/GUI/JusPrin/Workspace/Workspace.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <wx/filedlg.h>
#include <wx/gdicmn.h>
#include <wx/timer.h>
#include <wx/utils.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/webview.h>

namespace Slic3r::GUI::JusPrin {

namespace {

// How long the page may take to load and complete the hello handshake before
// the internal-connection error is shown.
constexpr int kHandshakeDeadlineMs = 20000;

constexpr int kHandshakeTimerId = wxID_HIGHEST + 1802;

// The translation for the JusPrin files that build without wxWidgets
// (Support/Translate.hpp), installed when the app starts. It only stores the
// function; the text is translated when it is shown.
[[maybe_unused]] const bool translator_installed =
    (install_translator([](const char* english) { return I18N::translate_utf8(english); }),
     install_plural_translator([](const char* singular, const char* plural, unsigned n) {
         return I18N::translate_utf8(singular, plural, n);
     }),
     true);

boost::filesystem::path agent_page_path()
{
    return boost::filesystem::path(resources_dir()) / "jusprin" / "agent" / "index.html";
}

wxString agent_page_url(AgentPageMode mode)
{
    wxString url;
    if (const char* dev = std::getenv("JUSPRIN_AGENT_DEV_URL"); dev != nullptr && *dev != '\0') {
        url = wxString::FromUTF8(dev);
    } else {
        url = page_url("agent");
        if (url.empty())
            return {};
    }
    if (mode == AgentPageMode::PrinterPanel)
        url += "?panel=printer";
    else if (mode == AgentPageMode::Preferences)
        url += "?panel=preferences";
    else if (mode == AgentPageMode::OrcaImport)
        url += "?panel=orca-import";
    else if (mode == AgentPageMode::Guide)
        url += "?panel=guide";
    return with_page_language(url);
}

std::unique_ptr<Agent::ProjectPersistence> in_memory_document(Workspace::IWorkspace& workspace)
{
    Agent::ProjectPersistence::Config storage;
    storage.in_memory = true;
    return std::make_unique<Agent::ProjectPersistence>(workspace, std::move(storage));
}

} // namespace

AgentWebView::AgentWebView(wxWindow*                  parent,
                           const ShellTheme&          theme,
                           Workspace::IWorkspace&     workspace,
                           Agent::ProjectPersistence& persistence,
                           Agent::AgentAvailability   availability,
                           Agent::AgentServicePtr      agent,
                           Agent::AgentSetupServicePtr setup,
                           AgentPageMode               mode)
    : AgentWebView(parent, theme, workspace, &persistence, nullptr, availability, std::move(agent), std::move(setup), mode)
{}

AgentWebView::AgentWebView(wxWindow*                   parent,
                           const ShellTheme&           theme,
                           Workspace::IWorkspace&      workspace,
                           Agent::AgentAvailability    availability,
                           Agent::AgentServicePtr      agent,
                           Agent::AgentSetupServicePtr setup,
                           AgentPageMode               mode)
    : AgentWebView(parent, theme, workspace, nullptr, in_memory_document(workspace), availability, std::move(agent), std::move(setup),
                   mode)
{}

AgentWebView::AgentWebView(wxWindow*                                  parent,
                           const ShellTheme&                          theme,
                           Workspace::IWorkspace&                     workspace,
                           Agent::ProjectPersistence*                 borrowed,
                           std::unique_ptr<Agent::ProjectPersistence> own_document,
                           Agent::AgentAvailability                   availability,
                           Agent::AgentServicePtr                     agent,
                           Agent::AgentSetupServicePtr                setup,
                           AgentPageMode                              mode)
    : wxPanel(parent, wxID_ANY)
    , m_theme(theme)
    , m_own_document(std::move(own_document))
    , m_host(std::make_unique<Agent::AgentHost>(workspace, borrowed != nullptr ? *borrowed : *m_own_document, availability, GUI_App::dark_mode(),
                                                std::move(agent), std::move(setup)))
    , m_handshake_timer(this, kHandshakeTimerId)
{
    m_host->set_page_error_handler([](const std::string& error, const std::string& where, const std::string& event) {
        report_unexpected_error("running the app page's code", error, where, event);
    });
    m_host->set_step_listener([](const char* category, const std::string& step) { sentry_breadcrumb(category, step); });
    m_host->set_unexpected_error_handler([](const std::string& doing, std::exception_ptr error) {
        try {
            std::rethrow_exception(error);
        } catch (const Agent::ToolCallFailure&) {
            report_if_automatic(doing, describe_current_exception());
        } catch (...) {
            report_unexpected_error(doing, describe_current_exception());
        }
    });
    m_host->set_chat_titles_file((boost::filesystem::path(data_dir()) / "jusprin" / "chat-titles.json").string());
    m_host->set_mcp_cli_runner([this](const std::vector<std::string>& arguments, Agent::AgentHost::McpCliDone done) {
        start_mcp_setup_command(this, arguments, [complete = std::move(done)](McpSetupResult result) {
            complete(result.success, std::move(result.diagnostic));
        });
    });
    // The host resolves which file this is; it only lacks a way to show it.
    // Deferred rather than called inline: this runs inside the web view's
    // script-message handler, and handing the file manager the main thread
    // before that handler returns is a way to stall the view's own message
    // pump. Nothing here depends on the reveal having happened.
    m_host->set_reveal_path_handler([this](const std::string& path) {
        CallAfter(reported("showing a file in its folder", [path] { desktop_open_any_folder(path); }));
    });
    // The account's sign-in opens Google's page, and the pages it links to,
    // in the desktop's browser; deferred like the reveal above.
    m_host->set_url_opener([this](const std::string& url) {
        CallAfter(reported("opening a link in the browser", [url] { wxLaunchDefaultBrowser(wxString::FromUTF8(url)); }));
    });
    // The composer's + menu asks for one kind of file; the host names the
    // extensions and the dialog filters to them, upper case too, since some
    // platforms match the wildcard case-sensitively. Deferred like the reveal
    // above: a modal dialog must not run inside the script-message handler.
    m_host->set_file_picker([this](const Agent::AgentHost::FilePickerRequest& request,
                                   std::function<void(std::vector<std::string>)> done) {
        CallAfter(reported("attaching the chosen files", [this, request, done = std::move(done)] {
            wxString patterns;
            for (const std::string& extension : request.extensions) {
                const wxString lower = wxString::FromUTF8(extension);
                patterns += (patterns.empty() ? "" : ";") + ("*." + lower) + ";*." + lower.Upper();
            }
            const wxString wildcard = wxString::FromUTF8(request.description) + " (" + patterns + ")|" + patterns;
            wxFileDialog dialog(this, _L("Attach files"), wxEmptyString, wxEmptyString, wildcard,
                                wxFD_OPEN | wxFD_FILE_MUST_EXIST | wxFD_MULTIPLE);
            std::vector<std::string> chosen;
            if (dialog.ShowModal() == wxID_OK) {
                wxArrayString paths;
                dialog.GetPaths(paths);
                for (const wxString& path : paths)
                    chosen.push_back(path.ToUTF8().data());
            }
            done(std::move(chosen));
        }));
    });
    m_host->set_image_thumbnail_maker(
        [](const std::string& bytes) { return Agent::image_thumbnail_data_url(bytes); });
    m_host->set_image_for_model([](const std::string& bytes) -> std::optional<std::pair<std::string, std::string>> {
        if (auto shrunk = Agent::image_for_model(bytes))
            return std::make_pair(std::move(shrunk->mime), std::move(shrunk->bytes));
        return std::nullopt;
    });
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    SetSizer(sizer);

    // Internal-connection error surface; hidden until a failure occurs.
    m_error_panel = new wxPanel(this, wxID_ANY);
    auto* error_sizer = new wxBoxSizer(wxVERTICAL);
    m_error_title  = new wxStaticText(m_error_panel, wxID_ANY, _L("The AI panel could not connect"));
    m_error_detail = new wxStaticText(m_error_panel, wxID_ANY, wxEmptyString);
    auto* retry_button = new Button(m_error_panel, _L("Retry"));
    m_retry_button = retry_button;
    retry_button->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { reload(); });
    m_return_button = new Button(m_error_panel, _L("Back to Prepare"));
    m_manual_button = new Button(m_error_panel, _L("Open filament settings"));
    m_return_button->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { if (m_on_error_return) m_on_error_return(); });
    m_manual_button->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { if (m_on_error_manual) m_on_error_manual(); });
    m_return_button->Hide();
    m_manual_button->Hide();
    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    actions->Add(retry_button, 0);
    actions->Add(m_return_button, 0, wxLEFT, FromDIP(8));
    actions->Add(m_manual_button, 0, wxLEFT, FromDIP(8));
    error_sizer->AddSpacer(FromDIP(24));
    error_sizer->Add(m_error_title, 0, wxLEFT | wxRIGHT, FromDIP(16));
    error_sizer->AddSpacer(FromDIP(8));
    error_sizer->Add(m_error_detail, 0, wxLEFT | wxRIGHT | wxEXPAND, FromDIP(16));
    error_sizer->AddSpacer(FromDIP(16));
    error_sizer->Add(actions, 0, wxLEFT, FromDIP(16));
    m_error_panel->SetSizer(error_sizer);
    m_error_panel->Hide();
    sizer->Add(m_error_panel, 1, wxEXPAND);
    // Fonts and colours come from the theme here and on every appearance
    // change; they must be in place before a load failure below wraps the
    // detail text.
    apply_appearance(GUI_App::dark_mode());

    m_page_url = agent_page_url(mode);
    if (m_page_url.empty()) {
        fail_bridge(_L("The packaged AI page is missing from this build."), "the packaged AI page is missing");
    } else {
        m_webview  = WebView::CreateWebView(this, m_page_url, page_handlers());
        if (m_webview == nullptr) {
            fail_bridge(_L("The system web view could not be created."), "the system web view could not be created");
        } else {
            sizer->Add(m_webview, 1, wxEXPAND);
            m_webview->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &AgentWebView::on_script_message, this);
            m_webview->Bind(wxEVT_WEBVIEW_ERROR, &AgentWebView::on_load_error, this);
            m_webview->Bind(wxEVT_WEBVIEW_NAVIGATING, [this](wxWebViewEvent& event) {
                // wx reports frames inside the page too, such as Account's
                // server box (about:srcdoc). Those leave the page and its
                // handshake as they are. The main-frame flag (GetInt) is not
                // set on GTK, so the URL decides: the page itself is never an
                // about: URL.
                if (event.GetURL().StartsWith("about:")) {
                    event.Skip();
                    return;
                }
                // A file let go on the page (DroppedFileUrl.hpp). The view
                // stays on its page, and the page is asked whether the point
                // is on the message box, which attaches the file.
                if (const std::optional<wxString> file =
                        dropped_file(event.GetURL(), wxString::FromUTF8(agent_page_path().string()))) {
                    event.Veto();
                    const wxPoint point = m_webview->ToDIP(m_webview->ScreenToClient(wxGetMousePosition()));
                    m_host->offer_dropped_file(file->ToUTF8().data(), point.x, point.y);
                    return;
                }
                // Every (re)load needs a fresh handshake before other traffic.
                m_host->reset_page();
                m_handshake_timer.StartOnce(kHandshakeDeadlineMs);
                event.Skip();
            });

            m_host->set_send([this](const std::string& envelope) {
                if (m_webview == nullptr)
                    return;
                wxString script = "window.__jusprinBridge && window.__jusprinBridge.deliver(";
                script += wxString::FromUTF8(envelope);
                script += ")";
                WebView::RunScript(m_webview, script);
            });
            m_host->set_handshake_listener([this]() {
                m_handshake_timer.Stop();
                hide_bridge_error();
            });
            m_handshake_timer.StartOnce(kHandshakeDeadlineMs);
        }
    }

    Bind(wxEVT_TIMER, reported("checking the app page's handshake", [this](wxTimerEvent& event) {
        if (event.GetId() == kHandshakeTimerId)
            on_handshake_deadline(event);
        else
            event.Skip();
    }));
}

AgentWebView::~AgentWebView()
{
    m_handshake_timer.Stop();
    // The webview outlives this frame's teardown callbacks in wx's child
    // destruction order; drop the transport first so the host cannot run
    // script against a dying view.
    m_host->set_send({});
    m_host->set_handshake_listener({});
}

void AgentWebView::on_script_message(wxWebViewEvent& event)
{
    const std::string text = event.GetString().ToUTF8().data();
    // The top of this entry point (AGENTS.md, Error handling): a failure in
    // handling the message ends here, where it is reported. The message's
    // type says what the app was doing.
    try {
        m_host->on_page_message(text);
    } catch (...) {
        const nlohmann::json envelope = nlohmann::json::parse(text, nullptr, false);
        const std::string    type     = envelope.is_object() ? envelope.value("type", std::string()) : std::string();
        report_unexpected_error("handling the app page's " + (type.empty() ? std::string("unreadable") : type) + " message",
                                describe_current_exception());
    }
}

void AgentWebView::on_load_error(wxWebViewEvent& event)
{
    m_last_load_error = event.GetString();
    BOOST_LOG_TRIVIAL(error) << "JusPrin agent page failed to load: " << m_last_load_error.ToUTF8();
    fail_bridge(_L("The AI page failed to load."), "the AI page failed to load");
}

void AgentWebView::on_handshake_deadline(wxTimerEvent&)
{
    if (!m_host->handshake_complete())
        fail_bridge(_L("The AI page did not complete the bridge handshake."), "the AI page did not complete the bridge handshake");
}

void AgentWebView::reload()
{
    hide_bridge_error();
    m_last_load_error.clear();
    if (m_webview != nullptr && !m_page_url.empty()) {
        m_host->reset_page();
        m_handshake_timer.StartOnce(kHandshakeDeadlineMs);
        WebView::LoadUrl(m_webview, m_page_url);
    } else {
        // Without a webview (missing bundle or creation failure) retry can
        // only re-check the packaged page.
        const boost::filesystem::path page = agent_page_path();
        if (boost::filesystem::exists(page))
            show_bridge_error(_L("Restart the application to load the AI page."));
        else
            show_bridge_error(_L("The packaged AI page is missing from this build."));
    }
}

void AgentWebView::set_error_fallback_actions(const wxString& return_label,
                                              const wxString& manual_label,
                                              std::function<void()> on_return,
                                              std::function<void()> on_manual)
{
    m_on_error_return = std::move(on_return);
    m_on_error_manual = std::move(on_manual);
    m_return_button->SetLabel(return_label);
    m_manual_button->SetLabel(manual_label);
    m_return_button->Show(static_cast<bool>(m_on_error_return));
    m_manual_button->Show(static_cast<bool>(m_on_error_manual));
    m_error_panel->Layout();
}

wxString AgentWebView::diagnostics_text(const wxString& reason) const
{
    wxString text = reason;
    text += "\n\n";
    text += _L("This is an internal connection between the application and its AI panel, not a network service.");
    text += "\n";
    text += wxString::Format("URL: %s", m_page_url.empty() ? wxString::FromUTF8(agent_page_path().string()) : m_page_url);
    if (!m_last_load_error.empty())
        // TRN %1% is the web view's own error text.
        text += "\n" + format_wxstr(_L("Last load error: %1%"), m_last_load_error);
    // TRN The messages the app and its AI panel exchanged. %1% and %2% are counts.
    text += "\n" + format_wxstr(_L("Bridge traffic: %1% sent / %2% received"),
                                static_cast<unsigned long long>(m_host->messages_sent()),
                                static_cast<unsigned long long>(m_host->messages_received()));
    return text;
}

void AgentWebView::show_bridge_error(const wxString& reason)
{
    // The panel's own words, with the page's URL, its load error and the
    // traffic counts.
    BOOST_LOG_TRIVIAL(error) << "JusPrin AI page shows its connection error: " << diagnostics_text(reason).ToUTF8().data();
    m_error_detail->SetLabel(diagnostics_text(reason));
    m_error_detail->Wrap(std::max(FromDIP(160), GetClientSize().GetWidth() - FromDIP(32)));
    if (m_webview != nullptr)
        m_webview->Hide();
    m_error_panel->Show();
    Layout();
}

void AgentWebView::fail_bridge(const wxString& reason, const std::string& what)
{
    show_bridge_error(reason);
    std::string error = what + " at " + (m_page_url.empty() ? agent_page_path().string() : std::string(m_page_url.ToUTF8().data()));
    if (!m_last_load_error.empty())
        error += ": " + std::string(m_last_load_error.ToUTF8().data());
    report_unexpected_error("starting the AI panel", error);
}

void AgentWebView::enable_chat_model_choice(AppConfig* config)
{
    // A list arrives on Http's thread; CallAfter brings it to this window's
    // thread, and drops it if the window is gone by then.
    m_host->set_chat_model_source(Agent::make_chat_model_source(config, [this](std::function<void()> deliver) {
        CallAfter(reported("showing the AI models list", std::move(deliver)));
    }));
}

void AgentWebView::hide_bridge_error()
{
    if (!m_error_panel->IsShown())
        return;
    m_error_panel->Hide();
    if (m_webview != nullptr)
        m_webview->Show();
    Layout();
}

void AgentWebView::apply_appearance(bool dark)
{
    const ShellPalette& palette = m_theme.palette(dark);
    SetBackgroundColour(palette.surface_subtle);
    m_error_panel->SetBackgroundColour(palette.surface_subtle);
    style_label(*m_error_title, m_theme, TextRole::BodyBold, palette.text_primary);
    style_label(*m_error_detail, m_theme, TextRole::Label, palette.text_secondary);
    style_button(*m_retry_button, m_theme, palette, m_theme.metrics().button.compact);
    style_button(*m_return_button, m_theme, palette, m_theme.metrics().button.compact);
    style_button(*m_manual_button, m_theme, palette, m_theme.metrics().button.compact);
    m_host->set_appearance(dark);
    Refresh();
}

} // namespace Slic3r::GUI::JusPrin
