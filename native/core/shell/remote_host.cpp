// winsock2.h before windows.h: iphlpapi.h requires it and ws2ipdef.h pulls in netioapi.h.
#include <winsock2.h>
#include <windows.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <wtsapi32.h>

#include "shell/remote_host.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

namespace atrium {

namespace {

struct HostProcesses {
    std::vector<DWORD> uu, toDesk, uuUi;
};

// Include the ToDesk service in session zero as well as this session's UI.
HostProcesses FindHosts()
{
    HostProcesses hosts;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    DWORD session = 0;
    if (snapshot == INVALID_HANDLE_VALUE)
        return hosts;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &session)) {
        PROCESSENTRY32W entry{sizeof(entry)};
        for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
            DWORD hostSession = 0;
            if (_wcsicmp(entry.szExeFile, L"GameViewer.exe") == 0)
                hosts.uuUi.push_back(entry.th32ProcessID);
            if ((_wcsicmp(entry.szExeFile, L"ToDesk.exe") == 0 || _wcsicmp(entry.szExeFile, L"ToDesk_Service.exe") == 0) &&
                (!ProcessIdToSessionId(entry.th32ProcessID, &hostSession) || !hostSession || hostSession == session))
                hosts.toDesk.push_back(entry.th32ProcessID);
            // It runs elevated: the lookup is often refused (access denied), and then it counts.
            else if (_wcsicmp(entry.szExeFile, L"GameViewerServer.exe") == 0 &&
                     (!ProcessIdToSessionId(entry.th32ProcessID, &hostSession) || hostSession == session))
                hosts.uu.push_back(entry.th32ProcessID);
        }
    }
    CloseHandle(snapshot);
    return hosts;
}

// The whole table; it can grow between the size query and the read.
template<typename Read> std::vector<BYTE> ReadTable(Read read)
{
    std::vector<BYTE> buffer;
    DWORD size = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        const DWORD result = read(buffer.empty() ? nullptr : buffer.data(), &size);
        if (result == NO_ERROR && !buffer.empty())
            return buffer;
        if (result != ERROR_INSUFFICIENT_BUFFER)
            return {};
        buffer.resize(size + 4096);
        size = DWORD(buffer.size());
    }
    return {};
}

template<typename Table, typename Each> void ForRows(const std::vector<BYTE>& buffer, Each each)
{
    if (buffer.size() < sizeof(Table))
        return;
    const auto* table = reinterpret_cast<const Table*>(buffer.data());
    for (DWORD i = 0; i < table->dwNumEntries; ++i)
        each(table->table[i]);
}

bool Owns(const std::vector<DWORD>& pids, DWORD pid) { return std::find(pids.begin(), pids.end(), pid) != pids.end(); }

bool HasUuWindowPair(const HostProcesses& hosts)
{
    if (hosts.uu.empty() || hosts.uuUi.empty())
        return false;
    struct Search {
        const HostProcesses& processes;
        bool server = false, tool = false;
    } search{hosts};
    EnumWindows(
        [](HWND window, LPARAM param) -> BOOL {
            auto& s = *reinterpret_cast<Search*>(param);
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            const bool server = Owns(s.processes.uu, pid);
            if (!server && !Owns(s.processes.uuUi, pid))
                return TRUE;
            wchar_t cls[128]{};
            GetClassNameW(window, cls, 128);
            if (server)
                s.server |= std::wstring_view(cls).starts_with(L"UURemoteClass_");
            else
                s.tool |= UuSessionTool(cls, IsWindowVisible(window) != FALSE);
            return !s.server || !s.tool;
        },
        reinterpret_cast<LPARAM>(&search));
    return search.server && search.tool;
}

RemoteEvidence DetectHostTraffic(const HostProcesses& hosts)
{
    if (hosts.uu.empty() && hosts.toDesk.empty())
        return RemoteEvidence::None;
    RemoteHostSockets uu, toDesk;
    const auto count = [&](DWORD pid, int RemoteHostSockets::* field) {
        if (Owns(hosts.uu, pid))
            ++(uu.*field);
        if (Owns(hosts.toDesk, pid))
            ++(toDesk.*field);
    };
    const auto udp = [](ULONG family) {
        return ReadTable([family](void* b, DWORD* n) { return GetExtendedUdpTable(b, n, FALSE, family, UDP_TABLE_OWNER_PID, 0); });
    };
    const auto tcp = [](ULONG family) {
        return ReadTable([family](void* b, DWORD* n) { return GetExtendedTcpTable(b, n, FALSE, family, TCP_TABLE_OWNER_PID_CONNECTIONS, 0); });
    };
    ForRows<MIB_UDPTABLE_OWNER_PID>(udp(AF_INET), [&](const MIB_UDPROW_OWNER_PID& row) {
        if ((ntohl(row.dwLocalAddr) >> 24) != 127)
            count(row.dwOwningPid, &RemoteHostSockets::udp);
    });
    static constexpr UCHAR loopback6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    ForRows<MIB_UDP6TABLE_OWNER_PID>(udp(AF_INET6), [&](const MIB_UDP6ROW_OWNER_PID& row) {
        if (std::memcmp(row.ucLocalAddr, loopback6, sizeof(loopback6)) != 0)
            count(row.dwOwningPid, &RemoteHostSockets::udp);
    });
    ForRows<MIB_TCPTABLE_OWNER_PID>(tcp(AF_INET), [&](const MIB_TCPROW_OWNER_PID& row) {
        const bool loopback = (ntohl(row.dwRemoteAddr) >> 24) == 127;
        if (row.dwState == MIB_TCP_STATE_ESTAB && !loopback)
            count(row.dwOwningPid, &RemoteHostSockets::tcp);
    });
    ForRows<MIB_TCP6TABLE_OWNER_PID>(tcp(AF_INET6), [&](const MIB_TCP6ROW_OWNER_PID& row) {
        if (row.dwState == MIB_TCP_STATE_ESTAB && std::memcmp(row.ucRemoteAddr, loopback6, sizeof(loopback6)) != 0)
            count(row.dwOwningPid, &RemoteHostSockets::tcp);
    });
    return std::max(RemoteHostInSession(RemoteHostKind::UU, uu), RemoteHostInSession(RemoteHostKind::ToDesk, toDesk));
}

enum class ProbeState { Idle, Running, Ready };
std::atomic<ProbeState> state{ProbeState::Idle};
RemoteEvidence sample{};
UINT completionMessage = 0;

void CALLBACK ReadRemoteHost(PTP_CALLBACK_INSTANCE, void* host)
{
    sample = ProbeRemoteHost();
    const UINT message = completionMessage;
    state.store(ProbeState::Ready);
    PostMessageW(static_cast<HWND>(host), message, 0, 0);
}

} // namespace

RemoteEvidence ProbeRemoteHost()
{
    LPWSTR buffer = nullptr;
    DWORD size = 0;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSClientProtocolType, &buffer, &size)) {
        USHORT protocol = 0;
        if (size >= sizeof(protocol))
            std::memcpy(&protocol, buffer, sizeof(protocol));
        WTSFreeMemory(buffer);
        if (protocol != 0)
            return RemoteEvidence::Strong;
    } else if (GetSystemMetrics(SM_REMOTESESSION)) {
        return RemoteEvidence::Strong;
    }
    const auto hosts = FindHosts();
    return HasUuWindowPair(hosts) ? RemoteEvidence::Strong : DetectHostTraffic(hosts);
}

void QueueRemoteProbe(HWND host, UINT message)
{
    ProbeState expected = ProbeState::Idle;
    if (!state.compare_exchange_strong(expected, ProbeState::Running))
        return;
    completionMessage = message;
    if (!TrySubmitThreadpoolCallback(ReadRemoteHost, host, nullptr))
        state.store(ProbeState::Idle);
}

bool ConsumeRemoteProbe(RemoteEvidence& evidence)
{
    if (state.load() != ProbeState::Ready)
        return false;
    evidence = sample;
    state.store(ProbeState::Idle);
    return true;
}

} // namespace atrium
