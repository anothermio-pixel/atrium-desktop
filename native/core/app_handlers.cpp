#include "app_handlers.h"

#include "app_launch.h"
#include "app_runtime.h"
#include "bar.h"
#include "desktop_helpers.h"
#include "extras_host.h"
#include "guard_process.h"
#include "host_messages.h"
#include "localization.h"
#include "log.h"
#include "notice_actions.h"
#include "posted.h"
#include "settings_server.h"
#include "shell/displays.h"
#include "shell/feishu_source.h"
#include "shell/games.h"
#include "shell/ime_status.h"
#include "shell/notification_listener.h"
#include "shell/shell_taskbar.h"
#include "shell/system_chrome.h"
#include "shell/tray_model.h"
#include "shell/update_checker.h"
#include "shell/usb_volume.h"
#include "shell/wechat_source.h"
#include "shell/win_key.h"
#include "ui/control_center.h"
#include "ui/desktop_widgets.h"
#include "ui/ime_bubble.h"
#include "ui/menu_bar.h"
#include "ui/notifications.h"
#include "ui/start_menu.h"
#include "ui/tray_panel.h"
#include "win32_path.h"

#include <appmodel.h>
#include <dbt.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <tuple>

namespace atrium {

namespace {

// A settled change also shows in the bottom bubble, but only while the bar on
// that display is hidden — its input method entry already shows the glyph
// otherwise. A fullscreen window in front (a game, a video: it covers the
// screen, not just its work area) keeps the bubble quiet.
void ShowImeBubble(HWND foreground, const ImeStatus& status)
{
    if (!g_app.barOn.value_or(true) || !g_app.ime || !g_app.imeBubble)
        return; // the bar is off with Windows' taskbar back: it shows its own
    const HMONITOR monitor = MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST);
    Bar* bar = g_app.bar && g_app.bar->Monitor() == monitor ? g_app.bar.get() : nullptr;
    if (!bar)
        for (const auto& secondary : g_app.secondaryBars)
            if (secondary->Monitor() == monitor) {
                bar = secondary.get();
                break;
            }
    if (bar && bar->ShownOnScreen())
        return;
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(monitor, &info))
        return;
    if (FullScreenInFront(monitor))
        return; // nothing is typed over a fullscreen window
    g_app.ime->Show(status, info.rcWork, int(info.rcMonitor.bottom));
    Log(L"ime: %s (layout %08lX) as the bubble", ImeGlyph(status).c_str(), status.layout);
}

void OnImeSample(ImeWatcher::Sample& sample)
{
    if (!g_app.imeOn || !g_app.imeWatcher)
        return;
    ImeStatus status = sample.status;
    status.caps = status.upper = g_app.imeWatcher->CapsLock();
    const bool changed = g_app.imeWatch.Update(sample.foreground, status);
    const ImeStatus& shown = g_app.imeWatch.State();
    if (shown.Empty())
        return;
    const std::wstring glyph = ImeGlyph(shown);
    ForBars([&](Bar& bar) { bar.SetIme(glyph); });
    ForMenuBars([&](MenuBar& bar) { bar.SetIme(glyph); });
    if (changed) {
        Log(L"ime: %s (layout %08lX)", glyph.c_str(), shown.layout);
        ShowImeBubble(sample.foreground, shown);
    }
}

void HandleBadgesMessage()
{
    if (g_app.gamePause.paused)
        return;
    if (g_app.displaySettings.barBadges && g_app.tasks && g_app.bar) {
        const std::vector<TaskItem> items = BarItems();
        ForBars([&](Bar& bar) { bar.SetItems(items); });
    }
}

bool MessengerMainInForeground(Messenger m, DWORD pid)
{
    if (m == Messenger::None)
        return false;
    const HWND fg = GetForegroundWindow();
    const HWND root = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
    if (!IsMessengerMainWindow(root, m) || MessengerOfProgram(ProgramOf(root)) != m)
        return false;
    DWORD fgPid = 0;
    GetWindowThreadProcessId(root, &fgPid);
    return pid == 0 || fgPid == pid || !HasOtherMessengerMainPid(m, fgPid, g_app.tray.get(), g_app.tasks.get(), g_app.wechat.get());
}

void PostMessengerCard(Messenger m, DWORD pid)
{
    if (!g_app.notes || !g_app.barOn.value_or(true) || !MessengerOn(m))
        return;
    if (MessengerMainInForeground(m, pid))
        return;
    if (m == Messenger::WeChat && g_app.wechat && g_app.wechat->ReadingPid(pid))
        return;
    Log(L"notify: %s flashed (pid %lu) with no card: a plain one", InfoOf(m).key, pid);
    const auto it = g_app.messengerSources.find({m, pid});
    const MessengerSourceMeta meta = it != g_app.messengerSources.end() ? it->second : MessengerSourceMeta{};
    g_app.notes->Post(BuildMessengerCardNotice(m, pid, meta));
    if (g_app.displaySettings.barBadges && !MessengerMainInForeground(m, pid)) {
        g_app.messengerBadges.OnMessage(m, pid);
        HandleBadgesMessage();
    }
}

void HandleTrayCallback(WPARAM w, LPARAM l)
{
    switch (LOWORD(l)) {
    case WM_CONTEXTMENU:
    case WM_RBUTTONUP: {
        POINT at{GET_X_LPARAM(w), GET_Y_LPARAM(w)}, cursor;
        if (GetCursorPos(&cursor) && (std::abs(at.x - cursor.x) > 48 || std::abs(at.y - cursor.y) > 48))
            at = cursor;
        ShowMenu(at);
        return;
    }
    case NIN_SELECT:
    case NIN_KEYSELECT:
    case WM_LBUTTONDBLCLK:
        if (g_app.widgets)
            g_app.widgets->ClearAddTarget();
        OpenSettings();
        return;
    default: break;
    }
}

void HandleWinKeyMessage(WPARAM w)
{
    Bar* bar = WinKeyBar();
    if (!bar)
        return;
    if (w) {
        HWND fg = GetForegroundWindow();
        ForegroundAttach attach(fg);
        AllowSetForegroundWindow(ASFW_ANY);
        bar->ActivateIndex(int(w) - 1);
    } else if (g_app.start->Visible()) {
        g_app.start->Close(false);
    } else if (const RECT r = bar->BarRect(); GameInFront(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST)) && bar->RevealOverGame()) {
        Log(L"winkey: the bar over a game");
    } else {
        HWND fg = GetForegroundWindow();
        if (IsSystemStartMenuWindow(fg)) {
            Log(L"winkey: system start menu is foreground; not opening Atrium start");
            return;
        }
        g_app.activeBar = bar;
        {
            ForegroundAttach attach(fg);
            if (g_app.displaySettings.startWithBar)
                bar->Reveal();
            g_app.start->Open(bar->BarRect(), bar->EntryRect(L"#start"), fg);
        }
        g_app.notes->PanelsChanged();
        if (GetForegroundWindow() != g_app.start->Hwnd())
            Log(L"winkey: the start menu did not get the focus");
    }
}

NoticeSourceSettings CurrentNoticeSourceSettings()
{
    const Settings& s = g_app.displaySettings;
    return {g_app.barOn.value_or(true), s.notifyListener, s.notifyWeChat, s.notifyQQ, s.notifyFeishu, s.notifyWeCom, s.notifyDingTalk};
}

struct QqCandidate {
    DWORD pid = 0;
    std::wstring tip;
    std::wstring hostKey;
    std::wstring windowTitle;
    bool flashing = false;
    ULONGLONG flashAt = 0;
};

std::map<DWORD, ULONGLONG>& RecentQqFlashes()
{
    static std::map<DWORD, ULONGLONG> flashes;
    return flashes;
}

bool IsPidAlive(DWORD pid)
{
    if (pid == 0)
        return true;
    HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!proc)
        return GetLastError() == ERROR_ACCESS_DENIED;
    const bool alive = WaitForSingleObject(proc, 0) == WAIT_TIMEOUT;
    CloseHandle(proc);
    return alive;
}

void PruneDeadMessengerPids(ULONGLONG now)
{
    auto& flashes = RecentQqFlashes();
    for (auto it = flashes.begin(); it != flashes.end();)
        it = (now - it->second > 30000 || !IsPidAlive(it->first)) ? flashes.erase(it) : std::next(it);
    for (auto it = g_app.messengerSources.begin(); it != g_app.messengerSources.end();) {
        if (it->first.second != 0 && !IsPidAlive(it->first.second)) {
            g_app.alerts.Cancel(it->first.first, it->first.second);
            it = g_app.messengerSources.erase(it);
        } else {
            ++it;
        }
    }
}

std::wstring QqAccountLabelFromTip(std::wstring_view tip)
{
    std::wstring folded = FoldCase(std::wstring(tip));
    if (folded.empty())
        return {};
    // Tray tips typically look like "QQ: Alice (12345)" or "QQ\nAlice".
    for (const std::wstring_view prefix : {std::wstring_view(L"qq:"), std::wstring_view(L"qq："), std::wstring_view(L"qq ")}) {
        if (folded.starts_with(prefix)) {
            folded.erase(0, prefix.size());
            break;
        }
    }
    const size_t nl = folded.find_first_of(L"\r\n");
    if (nl != std::wstring_view::npos) {
        const std::wstring_view head(folded.data(), nl);
        const std::wstring_view tail(folded.data() + nl + 1, folded.size() - nl - 1);
        if (head == L"qq" && !tail.empty())
            folded.assign(tail);
        else
            folded.resize(nl);
    }
    const size_t first = folded.find_first_not_of(L" \t");
    if (first == std::wstring_view::npos)
        return {};
    folded.erase(0, first);
    const size_t last = folded.find_last_not_of(L" \t");
    folded.resize(last + 1);
    return (folded == L"qq" || folded == L"tencent qq") ? std::wstring{} : folded;
}

QqCandidate& UpsertQqCandidate(std::vector<QqCandidate>& out, const std::map<DWORD, ULONGLONG>& recent, DWORD pid)
{
    for (QqCandidate& c : out)
        if (c.pid == pid)
            return c;
    const auto it = recent.find(pid);
    out.push_back({.pid = pid, .flashAt = it != recent.end() ? it->second : 0});
    return out.back();
}

void CollectQqTrayCandidates(std::vector<QqCandidate>& out, const std::map<DWORD, ULONGLONG>& recent)
{
    if (!g_app.tray)
        return;
    for (const TrayIcon& icon : g_app.tray->Icons()) {
        if (icon.pid == 0 || MessengerOfProgram(icon.exe) != Messenger::QQ)
            continue;
        QqCandidate& c = UpsertQqCandidate(out, recent, icon.pid);
        if (c.tip.empty())
            c.tip = icon.tip;
        if (c.hostKey.empty())
            c.hostKey = icon.hostKey;
        c.flashing = c.flashing || icon.flashing;
    }
}

void CollectQqTaskCandidates(std::vector<QqCandidate>& out, const std::map<DWORD, ULONGLONG>& recent)
{
    if (!g_app.tasks)
        return;
    for (const TaskItem& t : g_app.tasks->Snapshot()) {
        const PinnedApp pin = g_app.tasks->PinFor(t.key);
        const std::wstring baseKey(StripTaskKeyPid(t.key));
        const bool isQq = MessengerOfProgram(baseKey) == Messenger::QQ || MessengerOfProgram(pin.path) == Messenger::QQ ||
                          (!t.windows.empty() && MessengerOfProgram(ProgramOf(t.windows.front())) == Messenger::QQ);
        if (!isQq)
            continue;
        if (const DWORD keyPid = ParseTaskKeyPid(t.key); keyPid != 0) {
            QqCandidate& c = UpsertQqCandidate(out, recent, keyPid);
            if (c.windowTitle.empty())
                c.windowTitle = t.name;
        }
        for (HWND hw : t.windows) {
            DWORD pid = 0;
            if (GetWindowThreadProcessId(hw, &pid) && pid != 0) {
                QqCandidate& c = UpsertQqCandidate(out, recent, pid);
                if (c.windowTitle.empty())
                    c.windowTitle = t.name;
            }
        }
    }
}

std::vector<QqCandidate> CollectQqCandidates(ULONGLONG now)
{
    auto& recent = RecentQqFlashes();
    for (auto it = recent.begin(); it != recent.end();)
        it = (now - it->second > 30000) ? recent.erase(it) : std::next(it);

    std::vector<QqCandidate> out;
    CollectQqTrayCandidates(out, recent);
    CollectQqTaskCandidates(out, recent);
    return out;
}

template<class Pred> const QqCandidate* FindUniqueQqCandidate(const std::vector<QqCandidate>& candidates, Pred&& pred)
{
    const QqCandidate* match = nullptr;
    for (const QqCandidate& c : candidates) {
        if (!pred(c))
            continue;
        if (match)
            return nullptr;
        match = &c;
    }
    return match;
}

const QqCandidate* FindBestQqCandidate(const std::vector<QqCandidate>& candidates, const Notice& n, ULONGLONG now)
{
    if (candidates.size() == 1)
        return &candidates.front();
    const std::wstring text = FoldCase(n.title + L"\n" + n.body);
    if (const auto* match = FindUniqueQqCandidate(candidates, [&](const QqCandidate& c) {
            const std::wstring label = QqAccountLabelFromTip(c.tip);
            const std::wstring win = FoldCase(c.windowTitle);
            return (!label.empty() && text.find(label) != std::wstring::npos) || (!win.empty() && win != L"qq" && text.find(win) != std::wstring::npos);
        }))
        return match;
    if (const auto* flashing = FindUniqueQqCandidate(candidates, [](const QqCandidate& c) { return c.flashing; }))
        return flashing;
    if (const auto* recentFlash =
            FindUniqueQqCandidate(candidates, [&](const QqCandidate& c) { return c.flashAt != 0 && now >= c.flashAt && now - c.flashAt <= 8000; }))
        return recentFlash;
    const HWND fg = GetForegroundWindow();
    const HWND root = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
    if (!root || MessengerOfProgram(ProgramOf(root)) != Messenger::QQ)
        return nullptr;
    DWORD fgPid = 0;
    GetWindowThreadProcessId(root, &fgPid);
    return FindUniqueQqCandidate(candidates, [&](const QqCandidate& c) { return c.pid != fgPid; });
}

void CorrelateQqNotice(Notice& n)
{
    if (n.pid != 0) {
        if (n.trayHostKey.empty())
            if (const auto it = g_app.messengerSources.find({Messenger::QQ, n.pid}); it != g_app.messengerSources.end())
                n.trayHostKey = it->second.hostKey;
        return;
    }
    const ULONGLONG now = GetTickCount64();
    const std::vector<QqCandidate> candidates = CollectQqCandidates(now);
    const QqCandidate* match = candidates.empty() ? nullptr : FindBestQqCandidate(candidates, n, now);
    if (!match)
        return;
    n.pid = match->pid;
    if (!n.trayHostKey.empty())
        return;
    if (!match->hostKey.empty())
        n.trayHostKey = match->hostKey;
    else if (const auto it = g_app.messengerSources.find({Messenger::QQ, match->pid}); it != g_app.messengerSources.end())
        n.trayHostKey = it->second.hostKey;
}

bool IsBadgeAppMainWindow(HWND root)
{
    if (!root || GetWindow(root, GW_OWNER) != nullptr || (GetWindowLongPtrW(root, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0)
        return false;
    return IsWindowVisible(root) && IsWindowEnabled(root) && !IsIconic(root);
}

bool BadgeAppMainInForeground(BadgeApp app)
{
    if (app == BadgeApp::None)
        return false;
    const HWND fg = GetForegroundWindow();
    const HWND root = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
    return IsBadgeAppMainWindow(root) && BadgeAppOfWindow(root) == app;
}

void RecordNoticeAppBadge(const Notice& n)
{
    if (n.source != L"windows" || !g_app.barOn.value_or(true) || !g_app.displaySettings.barBadges || !g_app.listener)
        return;
    const BadgeApp badgeApp = BadgeAppOfNotice(n.source, n.app, n.appId);
    if (badgeApp != BadgeApp::None && !BadgeAppMainInForeground(badgeApp) && g_app.appBadges.OnNotice(badgeApp, GetTickCount64()))
        HandleBadgesMessage();
}

void HandleNoticeMessage(LPARAM l)
{
    if (auto n = TakePosted<Notice>(l)) {
        if (!n->unread) {
            if (g_app.notes)
                g_app.notes->Post(*n);
            return;
        }
        const Messenger messenger = MessengerOfNotice(n->source, n->app, n->appId);
        RecordNoticeAppBadge(*n);
        const bool sourceActive = n->source == L"wechat"  ? bool(g_app.wechat) :
                                  n->source == L"feishu"  ? bool(g_app.feishu) :
                                  n->source == L"windows" ? bool(g_app.listener) :
                                                            true;
        if (g_app.notes && sourceActive && NoticeSourceEnabled(n->source, messenger, CurrentNoticeSourceSettings())) {
            if (messenger == Messenger::QQ)
                CorrelateQqNotice(*n);
            if (n->source == L"wechat" && n->unread && (n->title != Tr(L"New message") || !n->body.empty()))
                g_app.notes->Post(Notice{.source = L"wechat", .title = Tr(L"New message"), .unread = false, .pid = n->pid});
            g_app.notes->Post(*n);
            if (n->unread) {
                g_app.alerts.Noticed(messenger, GetTickCount64(), n->pid);
                const bool wechatTracked = messenger == Messenger::WeChat && g_app.wechat && g_app.wechat->ReadingPid(n->pid);
                if (g_app.displaySettings.barBadges && messenger != Messenger::None && !wechatTracked && !MessengerMainInForeground(messenger, n->pid)) {
                    g_app.messengerBadges.OnMessage(messenger, n->pid);
                    HandleBadgesMessage();
                }
            }
        }
    }
}

void HandleUpdateReadyMessage()
{
    if (g_app.gamePause.paused)
        return;
    if (g_app.updates && g_app.notes)
        g_app.updates->NotifyPrepared([](std::optional<Notice> card, bool silent) {
            return card ? g_app.notes->Post(std::move(*card), silent) : (g_app.notes->ClearPreparedUpdate(), true);
        });
}

void HandleStatusMessage(LPARAM l)
{
    auto status = TakePosted<SystemStatus>(l);
    if (!status)
        return;
    status->brightness = g_app.brightness;
    g_app.lastStatus = *status;
    if (g_app.gamePause.paused)
        return;
    ForBars([&](Bar& bar) { bar.SetStatus(*status); });
    g_app.control->SetStatus(*status), g_app.start->SetStatus(*status), g_app.widgets->SetStatus(*status);
    ForMenuBars([&](MenuBar& bar) { bar.SetStatus(*status); });
}

LRESULT HandleAddWidgetMessage(WPARAM w, LPARAM l)
{
    const bool valid = w <= WPARAM(WidgetKind::DeskApps) && l >= 0 && l <= LPARAM(WidgetSize::Large);
    return valid && g_app.widgetsOn && g_app.widgets->Add(WidgetKind(w), WidgetSize(l)) ? 1 : 0;
}

void HandleCatalogMessage(bool listChanged)
{
    if (listChanged && g_app.tasks)
        g_app.tasks->OnCatalogLoaded();
    if (g_app.start)
        g_app.start->Refresh(listChanged);
    if (g_app.extras)
        g_app.extras->OnCatalogChanged(listChanged);
}

void HandleTrayIconsMessage(HWND h, WPARAM w)
{
    if (w == 6) {
        if (g_app.trayPanel)
            g_app.trayPanel->YieldTopmostForPointerFallback();
        return;
    }
    if (w == 4 || w == 1) {
        SetTimer(h, kTrayFocusTimer, 600, nullptr);
        return;
    }
    if (w == 5) {
        if (g_app.trayPanel)
            g_app.trayPanel->Close();
        return;
    }
    if (w == 2 || w == 3) {
        KillTimer(h, kTrayFocusTimer);
        if (g_app.trayPanel)
            g_app.trayPanel->Close();
        static ULONGLONG lastTrayNotice = 0;
        const auto now = GetTickCount64();
        if (g_app.notes && (!lastTrayNotice || now - lastTrayNotice >= 30000)) {
            lastTrayNotice = now;
            Notice notice;
            notice.source = L"atrium";
            notice.app = L"Atrium";
            notice.title = Tr(w == 2 ? L"Use the Windows notification area" : L"Windows notification area is unavailable");
            notice.body = Tr(w == 2 ? L"Select the icon in the Windows hidden icons panel." :
                                      L"Temporarily turn off Hide system taskbar, open the hidden icons panel, and try again.");
            g_app.notes->Post(std::move(notice));
        }
        return;
    }
    if (g_app.trayPanel)
        g_app.trayPanel->Refresh();
    ForMenuBars([](MenuBar& bar) { bar.TrayChanged(); });
    struct FlashingKey {
        std::wstring hostKey;
        DWORD pid = 0;
        std::wstring exe;
        std::wstring tip;
        bool operator==(const FlashingKey&) const = default;
    };
    static std::vector<FlashingKey> lastFlashing;
    std::vector<FlashingKey> flashing;
    if (g_app.tray) {
        for (const FlashingTrayIcon& icon : g_app.tray->FlashingIcons())
            flashing.push_back({icon.hostKey, icon.pid, icon.exe, icon.tip});
    }
    std::ranges::sort(flashing,
                      [](const auto& a, const auto& b) { return std::tie(a.hostKey, a.pid, a.exe, a.tip) < std::tie(b.hostKey, b.pid, b.exe, b.tip); });
    if (flashing != lastFlashing && g_app.tasks) {
        for (const auto& icon : flashing)
            if (std::ranges::none_of(lastFlashing, [&](const auto& p) { return p == icon; })) {
                MessengerFlashed(icon.exe, icon.pid, icon.hostKey);
                BadgeAppFlashed(nullptr, icon.exe);
            }
        lastFlashing = std::move(flashing);
        if (!g_app.gamePause.paused) {
            const auto items = BarItems();
            ForBars([&](Bar& bar) { bar.SetItems(items); });
        }
    }
}

void TrySignalReadyEvent(HWND h)
{
    if (g_app.readyEvent.empty()) {
        KillTimer(h, kReadyTimer);
        return;
    }
    if (!g_app.server || !g_app.server->Ready())
        return;
    HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, g_app.readyEvent.c_str());
    if (event) {
        SetEvent(event);
        CloseHandle(event);
        Log(L"core: ready event signalled");
    } else {
        Log(L"core: OpenEventW failed for ready event (%lu)", GetLastError());
    }
    g_app.readyEvent.clear();
    KillTimer(h, kReadyTimer);
}

bool HandleDeviceBroadcast(WPARAM w, LPARAM l)
{
    if (!g_app.usb || (w != DBT_DEVICEARRIVAL && w != DBT_DEVICEREMOVEPENDING && w != DBT_DEVICEQUERYREMOVEFAILED && w != DBT_DEVICEREMOVECOMPLETE))
        return false;
    UsbVolumes::Event event;
    event.kind = UINT(w);
    if (const auto* header = reinterpret_cast<const DEV_BROADCAST_HDR*>(l); header && header->dbch_devicetype == DBT_DEVTYP_VOLUME) {
        event.unitmask = reinterpret_cast<const DEV_BROADCAST_VOLUME*>(l)->dbcv_unitmask;
    } else if (!header || header->dbch_devicetype != DBT_DEVTYP_DEVICEINTERFACE ||
               reinterpret_cast<const DEV_BROADCAST_DEVICEINTERFACE_W*>(l)->dbcc_classguid != kVolumeInterface) {
        return false;
    }
    g_app.usb->Changed(event);
    return true;
}

void HandleUsbMessage()
{
    if (!g_app.usb)
        return;
    const std::vector<RemovedVolume> removed = g_app.usb->TakeRemoved();
    if (removed.empty() || !g_app.notes || !g_app.barOn.value_or(true))
        return;
    std::vector<std::wstring> names;
    bool ejected = true;
    for (const auto& volume : removed) {
        names.push_back(VolumeName(volume.label, volume.letter));
        if (!volume.ejected)
            ejected = false;
    }
    Notice notice;
    notice.source = L"usb";
    notice.app = L"Atrium";
    const std::wstring list = JoinNames(names);
    if (ejected) {
        notice.title = Tr(L"Safe to remove hardware");
        notice.body = TrFormat(L"\"%s\" can now be safely unplugged.", list.c_str());
    } else {
        notice.title = Tr(L"USB device removed");
        notice.body = TrFormat(L"\"%s\" has been removed from the computer.", list.c_str());
    }
    g_app.notes->Post(std::move(notice));
}

bool HandleHostTimer(HWND h, WPARAM w)
{
    if (w == kRemoteTimer)
        return PollRemoteControl(true), true;
    if (w == kReadyTimer)
        return TrySignalReadyEvent(h), true;
    if (w == kStatusTimer) {
        std::erase_if(g_app.drainingBars, [](const auto& bar) { return bar->WaitStopRendering(0); });
        if (!g_app.trayAdded)
            AddTrayIcon();
        if (g_app.guard && WaitForSingleObject(g_app.guard, 0) == WAIT_OBJECT_0) {
            Log(L"guard: it went away; started again");
            EnsureGuard(g_app.guard);
        }
        if (!g_app.gamePause.paused)
            UpdateStatus();
        ApplyTrayHostSetting(g_app.tray.get(), g_app.displaySettings.trayHost && g_app.shellReady); // one that failed is tried again
        if (g_app.chrome)
            g_app.chrome->Enforce();
        static ULONGLONG lastPruneAt = 0;
        const ULONGLONG now = GetTickCount64();
        if ((!g_app.messengerSources.empty() || !RecentQqFlashes().empty()) && now - lastPruneAt >= 30000) {
            lastPruneAt = now;
            PruneDeadMessengerPids(now);
        }
        SyncGamePause(false, true);
        return true;
    }
    if (w == kMessengerTimer) {
        KillTimer(h, kMessengerTimer);
        bool waiting = false;
        for (const auto& due : g_app.alerts.DueInstances(GetTickCount64(), &waiting))
            PostMessengerCard(due.messenger, due.pid);
        if (waiting)
            SetTimer(h, kMessengerTimer, 500, nullptr);
        return true;
    }
    if (w == kShellReadyTimer) {
        if (ShellTaskbarAgeMs() >= kShellSettledMs)
            ShellIsReady(L"its taskbar has been up a while");
        else if (GetTickCount64() - g_app.shellWaitAt >= kShellWaitMs)
            ShellIsReady(L"no answer within a minute");
        return true;
    }
    if (w == kDisplaySettleTimer) {
        KillTimer(h, kDisplaySettleTimer);
        if (g_app.displaysReady) {
            if (g_app.gamePause.paused) {
                g_app.displayChangedWhilePaused = true;
                return true;
            }
            Log(L"core: displays settled: renderers set up again");
            SyncDisplayBars(g_app.displaySettings, true);
            UpdateDesktopMonitor(true);
        }
        return true;
    }
    if (w == kTrayFocusTimer) {
        if (g_app.trayPanel && g_app.trayPanel->MenuSessionActive())
            return SetTimer(h, kTrayFocusTimer, 150, nullptr), true;
        return KillTimer(h, kTrayFocusTimer), RestoreHiddenOverflowFocus(g_app.trayPanel ? g_app.trayPanel->Previous() : nullptr), true;
    }
    return false;
}

void HandlePowerBroadcast(WPARAM w, LPARAM l)
{
    if ((w == PBT_APMRESUMEAUTOMATIC || w == PBT_APMRESUMESUSPEND) && g_app.updates)
        g_app.updates->OnPowerResume();
    else if (const auto* s = w == PBT_POWERSETTINGCHANGE ? reinterpret_cast<const POWERBROADCAST_SETTING*>(l) : nullptr;
             s && s->PowerSetting == kBrightnessSetting && s->DataLength == sizeof(DWORD)) {
        g_app.brightness = int(std::min<DWORD>(*reinterpret_cast<const DWORD*>(s->Data), 100));
        g_app.lastStatus.brightness = g_app.brightness;
        g_app.control->BrightnessChanged(g_app.brightness);
        UpdateStatus();
    }
}

void HandleDisplayOrDpiMessage(HWND h)
{
    InvalidateCachedDisplays();
    if (!g_app.displaysReady)
        return;
    if (g_app.gamePause.paused) {
        g_app.displayChangedWhilePaused = true;
        return;
    }
    if (g_app.chrome)
        g_app.chrome->Enforce();
    SyncDisplayBars(g_app.displaySettings, true);
    SetTimer(h, kDisplaySettleTimer, 2000, nullptr);
    UpdateDesktopMonitor(true);
}

void HandleSettingChangeMessage(WPARAM w)
{
    if (w == SPI_SETWORKAREA && g_app.displaysReady) {
        InvalidateCachedDisplays();
        if (g_app.gamePause.paused) {
            g_app.displayChangedWhilePaused = true;
            return;
        }
        SyncDisplayBars(g_app.displaySettings, true, true);
        UpdateDesktopMonitor(false);
    }
}

void HandleCloseMessage(HWND h)
{
    if (g_app.chrome)
        g_app.chrome->RestoreForExit();
    DestroyWindow(h);
}

void HandleEndSessionMessage(WPARAM w)
{
    if (w) {
        Log(L"core: session ending");
        if (g_app.chrome)
            g_app.chrome->RestoreForExit();
    }
}

void HandleDestroyMessage()
{
    g_app.openSettingsQueue.DetachAndClear();
    if (g_app.brightnessNotify)
        UnregisterPowerSettingNotification(g_app.brightnessNotify);
    if (g_app.usbNotify)
        UnregisterDeviceNotification(g_app.usbNotify);
    RemoveTrayIcon();
    g_app.host = nullptr;
    PostQuitMessage(0);
}

} // namespace

// The chat apps' own switches (Settings ▸ Notifications ▸ Sources); other apps' Windows
// notifications follow notifyListener.
bool MessengerOn(Messenger m) { return MessengerEnabled(m, CurrentNoticeSourceSettings()); }

void MessengerFlashed(const std::wstring& program, DWORD pid, const std::wstring& hostKey)
{
    const Messenger m = MessengerOfProgram(program);
    if (m == Messenger::None || !g_app.barOn.value_or(true) || !MessengerOn(m))
        return;
    const ULONGLONG now = GetTickCount64();
    if (m == Messenger::QQ && pid != 0)
        RecentQqFlashes()[pid] = now;
    auto& meta = g_app.messengerSources[{m, pid}];
    meta.program = FoldCase(program);
    if (!hostKey.empty())
        meta.hostKey = hostKey;
    if (m == Messenger::WeChat && g_app.wechat)
        g_app.wechat->Wake(pid);
    if (g_app.alerts.Flash(m, now, pid))
        SetTimer(g_app.host, kMessengerTimer, UINT(MessengerAlerts::kWaitMs + 100), nullptr);
}

BadgeApp BadgeAppOfWindow(HWND root)
{
    if (!root)
        return BadgeApp::None;
    if (const BadgeApp byExe = BadgeAppOfProgram(ProgramOf(root)); byExe != BadgeApp::None)
        return byExe;
    DWORD pid = 0;
    if (!GetWindowThreadProcessId(root, &pid) || pid == 0)
        return BadgeApp::None;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return BadgeApp::None;
    wchar_t aumid[256]{};
    UINT32 length = UINT32(std::size(aumid));
    const LONG rc = GetApplicationUserModelId(process, &length, aumid);
    CloseHandle(process);
    return rc == ERROR_SUCCESS && length > 1 ? BadgeAppOfAumid(aumid) : BadgeApp::None;
}

void BadgeAppFlashed(HWND window, const std::wstring& program)
{
    if (!g_app.barOn.value_or(true) || !g_app.displaySettings.barBadges)
        return;
    BadgeApp app = BadgeAppOfProgram(program);
    if (app == BadgeApp::None && window)
        app = BadgeAppOfWindow(window);
    if (app != BadgeApp::None && !BadgeAppMainInForeground(app) && g_app.appBadges.OnFlash(app, GetTickCount64()))
        HandleBadgesMessage();
}

bool WithdrawForegroundBadgeApp()
{
    const HWND fg = GetForegroundWindow();
    const HWND root = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
    if (!IsBadgeAppMainWindow(root))
        return false;
    const BadgeApp app = BadgeAppOfWindow(root);
    return app != BadgeApp::None && g_app.appBadges.ClearOnForeground(app);
}

void WaitForShell()
{
    if (ShellTaskbarAgeMs() >= kShellSettledMs) {
        g_app.shellReady = true;
        return;
    }
    g_app.shellWaitAt = GetTickCount64();
    Log(L"core: Explorer is still starting; the tray host and the taskbar's hiding wait for it");
    SetTimer(g_app.host, kShellReadyTimer, 500, nullptr);
}

void ShellIsReady(const wchar_t* why)
{
    if (g_app.shellReady)
        return;
    g_app.shellReady = true;
    KillTimer(g_app.host, kShellReadyTimer);
    Log(L"core: Explorer ready (%s) after %llu ms; tray host and taskbar take over", why, GetTickCount64() - g_app.shellWaitAt);
    ApplyShellSettings(g_app.displaySettings);
}

void HandleTaskbarCreated()
{
    ShellIsReady(L"its taskbar is up");
    g_app.trayAdded = false;
    AddTrayIcon();
    if (g_app.tray)
        g_app.tray->Refresh();
    if (g_app.chrome)
        g_app.chrome->OnShellRestart();
    if (g_app.widgets)
        g_app.widgets->OnShellRestart();
    ForBars([](Bar& bar) { bar.OnTaskbarCreated(); });
    ForMenuBars([](MenuBar& bar) { bar.OnTaskbarCreated(); });
}

bool HandleUiAndStatusMessage(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    result = 0;
    switch (m) {
    case WM_UPDATE_READY: HandleUpdateReadyMessage(); return true;
    case WM_TRAY: HandleTrayCallback(w, l); return true;
    case WM_OPEN_SETTINGS:
    case WM_OPEN_SETTINGS_QUEUED:
        return DispatchOpenSettingsMessage(m, g_app.openSettingsQueue, [](bool quiet, const wchar_t* target) {
            if (g_app.widgets)
                g_app.widgets->ClearAddTarget();
            if (quiet)
                OpenSettingsQuiet(target);
            else
                OpenSettings(target);
        });
    case WM_IME_STATE:
        if (auto sample = TakePosted<ImeWatcher::Sample>(l))
            OnImeSample(*sample);
        return true;
    case WM_WIN_KEY: HandleWinKeyMessage(w); return true;
    case WM_NOTICE: HandleNoticeMessage(l); return true;
    case WM_BADGES: HandleBadgesMessage(); return true;
    case WM_CATALOG: HandleCatalogMessage(w == 0); return true;
    case WM_VOLUME:
        if (!g_app.gamePause.paused)
            UpdateStatus();
        return true;
    case WM_STATUS: HandleStatusMessage(l); return true;
    case WM_REMOTE_PROBE: PollRemoteControl(false); return true;
    case WM_TRAY_ICONS: HandleTrayIconsMessage(h, w); return true;
    case WM_ATRIUM_ADD_WIDGET: result = HandleAddWidgetMessage(w, l); return true;
    case WM_ATRIUM_PICK_APPS: PickAppsForSettings(uint64_t(w), PickPurpose(l)); return true;
    case WM_ATRIUM_SETTINGS: ApplySettings(g_app.server->Current()); return true;
    case WM_ATRIUM_SERVER_READY: TrySignalReadyEvent(h); return true;
    case WM_ATRIUM_AGENT_DRAG_OVER: HandleAgentDragOverMessage(w); return true;
    case WM_ATRIUM_AGENT_DRAG_LEAVE: HandleAgentDragLeaveMessage(); return true;
    case WM_ATRIUM_AGENT_DROP_FILES: HandleAgentDropFilesMessage(l); return true;
    case WM_LISTENER_ACCESS: ApplyShellSettings(g_app.displaySettings); return true;
    case WM_GAME_WATCH: SyncGamePause(); return true;
    case WM_JUMP_LIST_READY: HandleAppMenuJumpListReady(l); return true;
    default: return false;
    }
}

bool HandleSystemAndLifecycleMessage(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    result = 0;
    switch (m) {
    case WM_POWERBROADCAST:
        HandlePowerBroadcast(w, l);
        result = TRUE;
        return true;
    case WM_DEVICECHANGE:
        if (HandleDeviceBroadcast(w, l)) {
            result = TRUE;
            return true;
        }
        return false;
    case WM_USB: HandleUsbMessage(); return true;
    case WM_TIMER: return HandleHostTimer(h, w);
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED: HandleDisplayOrDpiMessage(h); return true;
    case WM_SETTINGCHANGE: HandleSettingChangeMessage(w); return true;
    case WM_CLOSE: HandleCloseMessage(h); return true;
    case WM_ENDSESSION: HandleEndSessionMessage(w); return true;
    case WM_DESTROY: HandleDestroyMessage(); return true;
    default: return false;
    }
}

} // namespace atrium
