// Whether someone is remote controlling this desktop. Windows Remote Desktop says so
// itself; UU Remote (GameViewerServer.exe) and ToDesk keep running between sessions,
// so their presence alone says nothing: a session is the sockets they open for it.
#pragma once

#include <windows.h>
#include <string_view>

namespace atrium {

enum class RemoteHostKind { UU, ToDesk };

// A host process's sockets: UDP endpoints, and TCP connections established to
// another machine (loopback is its own processes talking).
struct RemoteHostSockets {
    int udp = 0;
    int tcp = 0;
};

// Strong: the media of a session (UDP). Weak: links alone, which a session
// through a relay has, but also a host reconnecting to its own servers.
enum class RemoteEvidence { None, Weak, Strong };

// UU Remote 4.48 creates a hidden Qt tool in the UI process during a session.
// Also require the server's UURemoteClass_ window on this desktop.
inline bool UuSessionTool(std::wstring_view cls, bool visible)
{
    if (visible || !cls.starts_with(L"Qt"))
        return false;
    cls.remove_prefix(2);
    const auto n = cls.find_first_not_of(L"0123456789");
    return n != 0 && n != std::wstring_view::npos && cls.substr(n) == L"QWindowToolSaveBits";
}

// UU Remote idles with one UDP endpoint and one TCP link to its account server;
// a session adds its media (P2P UDP, from a handful to a hundred endpoints) and
// relay links. ToDesk idles with one link to its server and no UDP.
inline RemoteEvidence RemoteHostInSession(RemoteHostKind kind, RemoteHostSockets s)
{
    const bool media = kind == RemoteHostKind::UU ? s.udp >= 3 : s.udp >= 1;
    const bool links = kind == RemoteHostKind::UU ? s.tcp >= 3 : s.tcp >= 2;
    return media ? RemoteEvidence::Strong : links ? RemoteEvidence::Weak : RemoteEvidence::None;
}

// On at once for strong evidence (the remote side must see the shell), for weak
// evidence on the second poll in a row; off only after `kOffPolls` polls in a row
// without any. A link blinking for a moment must not flip the glass.
struct RemoteSessionLatch {
    static constexpr int kOffPolls = 2;
    bool on = false;
    int misses = 0;
    bool weakBefore = false;
    bool Visible(bool manual, bool rustDesk) const { return manual || on || rustDesk; }
    bool Update(RemoteEvidence evidence)
    {
        const bool session = evidence == RemoteEvidence::Strong || (evidence == RemoteEvidence::Weak && (weakBefore || on));
        weakBefore = evidence != RemoteEvidence::None;
        if (session) {
            on = true, misses = 0;
        } else if (on && ++misses >= kOffPolls) {
            on = false, misses = 0;
        }
        return on;
    }
};

// Poll off the UI thread. Only one job can be in flight. The UI consumes
// each sample once, independent of settings changes and display refreshes.
RemoteEvidence ProbeRemoteHost();
void QueueRemoteProbe(HWND host, UINT message);
bool ConsumeRemoteProbe(RemoteEvidence& evidence);

} // namespace atrium
