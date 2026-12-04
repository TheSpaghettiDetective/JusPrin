#include "BambuSearchHearing.hpp"

#ifdef __APPLE__
#include "BambuSearchSocket.hpp"

#include <wx/app.h>
#include <wx/thread.h>
#include <wx/timer.h>
#endif

namespace Slic3r::GUI::JusPrin {

#ifdef __APPLE__
namespace {

constexpr int kNudgeEveryMs = 2000;

class SearchNudge : public wxTimer
{
public:
    void Notify() override
    {
        // Looked up each time: the plug-in opens the socket some time after
        // the search starts, and not at all while another app holds the port.
        if (const int socket = udp_socket_on_port(kBambuSearchPort); socket >= 0)
            nudge_socket(socket);
    }
};

void set_search_nudge(bool searching)
{
    // Never deleted: a timer deleted during static destruction would outlive wxWidgets.
    static SearchNudge* nudge = new SearchNudge;
    if (searching && !nudge->IsRunning())
        nudge->Start(kNudgeEveryMs);
    else if (!searching)
        nudge->Stop();
}

} // namespace
#endif

void keep_bambu_search_hearing(bool searching)
{
#ifdef __APPLE__
    // A timer belongs to the thread that starts it, and only the GUI thread runs one.
    if (wxIsMainThread())
        set_search_nudge(searching);
    else if (wxTheApp != nullptr)
        wxTheApp->CallAfter([searching] { set_search_nudge(searching); });
#else
    (void) searching;
#endif
}

} // namespace Slic3r::GUI::JusPrin
