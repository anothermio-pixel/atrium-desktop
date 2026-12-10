#include "app_runtime.h"

#include "app_handlers.h"
#include "app_launch.h"
#include "bar.h"
#include "bar_edge.h"
#include "desktop_helpers.h"
#include "extras_host.h"
#include "guard_process.h"
#include "host_messages.h"
#include "localization.h"
#include "log.h"
#include "render/capture.h"
#include "render/genie_mesh.h"
#include "render/shutdown_wait.h"
#include "settings_server.h"
#include "shell/app_catalog.h"
#include "shell/desktop_agent_client.h"
#include "shell/desktop_icons.h"
#include "shell/displays.h"
#include "shell/feishu_source.h"
#include "shell/game_pause.h"
#include "shell/games.h"
#include "shell/ime_status.h"
#include "shell/messengers.h"
#include "shell/notification_listener.h"
#include "shell/shell_launch.h"
#include "shell/system_chrome.h"
#include "shell/task_model.h"
#include "shell/tray_model.h"
#include "shell/update_checker.h"
#include "shell/wechat_source.h"
#include "shell/win_key.h"
#include "ui/calendar_panel.h"
#include "ui/control_center.h"
#include "ui/desktop_widgets.h"
#include "ui/genie_minimize.h"
#include "ui/glass_menu.h"
#include "ui/menu_bar.h"
#include "ui/ime_bubble.h"
#include "ui/notifications.h"
#include "ui/popup_theme.h"
#include "ui/stage_host.h"
#include "ui/start_menu.h"
#include "ui/tray_panel.h"
#include "ui/window_preview.h"
#include "win32_path.h"

#include <shellscalingapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <optional>

namespace atrium {

namespace {

bool RemoteHostPresent()
{
    if (GetSystemMetrics(SM_REMOTESESSION))
        return true;
    const winrt::handle snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)};
    DWORD session = 0;
    if (snapshot.get() == INVALID_HANDLE_VALUE || !ProcessIdToSessionId(GetCurrentProcessId(), &session))
        return false;
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL ok = Process32FirstW(snapshot.get(), &entry); ok; ok = Process32NextW(snapshot.get(), &entry)) {
        if (_wcsicmp(entry.szExeFile, L"GameViewerServer.exe") != 0 && _wcsicmp(entry.szExeFile, L"ToDesk.exe") != 0)
            continue;
        DWORD hostSession = 0;
        if (ProcessIdToSessionId(entry.th32ProcessID, &hostSession) && hostSession == session)
            return true;
    }
    return false;
}

void ApplyImeSettings(const Settings& s)
{
    const bool barIme = s.bar && s.imeStatus;
    const bool menuBarIme = MenuBarShowsIme(s.menuBar, s.menuBarItems);
    g_app.imeOn = ShouldEnableImeWatcher(s.bar, s.imeStatus, s.menuBar, s.menuBarItems);
    g_app.imeBubble = s.imeBubble;
    if (!s.imeBubble && g_app.ime)
        g_app.ime->Cancel();
    if (g_app.imeOn && !g_app.imeWatcher) {
        g_app.imeWatcher = std::make_unique<ImeWatcher>(g_app.host, WM_IME_STATE);
        g_app.imeWatch.Reset();
    } else if (!g_app.imeOn && g_app.imeWatcher) {
        g_app.imeWatcher.reset();
        g_app.imeWatch.Reset();
        ForBars([](Bar& bar) { bar.SetIme(L""); });
        if (g_app.menuBar)
            g_app.menuBar->SetIme(L"");
        if (g_app.ime)
            g_app.ime->Cancel(); // a bubble already on screen goes with the setting, not when its life ends
    }
    if (!barIme) {
        ForBars([](Bar& bar) { bar.SetIme(L""); });
    } else if (!g_app.imeWatch.State().Empty()) {
        const std::wstring glyph = ImeGlyph(g_app.imeWatch.State());
        ForBars([&](Bar& bar) { bar.SetIme(glyph); });
    }
    if (g_app.menuBar) {
        if (!menuBarIme)
            g_app.menuBar->SetIme(L"");
        else if (!g_app.imeWatch.State().Empty())
            g_app.menuBar->SetIme(ImeGlyph(g_app.imeWatch.State()));
    }
}

void ApplyNotificationSources(const Settings& s, bool badgesChanged)
{
    const bool toasts = s.notifyListener || s.notifyQQ || s.barBadges;
    if (s.bar && toasts && !g_app.listener)
        g_app.listener = std::make_unique<NotificationListener>(g_app.host, WM_NOTICE, WM_LISTENER_ACCESS);
    else if (!(s.bar && toasts) && g_app.listener)
        g_app.listener.reset();
    if (g_app.listener)
        g_app.listener->SetAlways(s.notifyAlways);
    const bool needWeChat = s.bar && (s.notifyWeChat || s.barBadges);
    if (needWeChat && !g_app.wechat)
        g_app.wechat = std::make_unique<WeChatSource>(g_app.host, WM_NOTICE, WM_BADGES);
    else if (!needWeChat && g_app.wechat)
        g_app.wechat.reset();
    if (g_app.wechat) {
        g_app.wechat->SetBlockOfficial(s.wechatBlockOfficial);
        g_app.wechat->SetPostCards(s.notifyWeChat);
        g_app.wechat->SetReadDb(s.wechatReadDb);
    }
    if (badgesChanged) {
        if (!s.barBadges) {
            g_app.messengerBadges.ClearAll();
            g_app.appBadges.ClearAll();
        }
        if (g_app.tasks && g_app.bar) {
            const std::vector<TaskItem> items = BarItems();
            ForBars([&](Bar& bar) { bar.SetItems(items); });
        }
    }
    if (s.bar && s.notifyFeishu && !g_app.feishu)
        g_app.feishu = std::make_unique<FeishuSource>(g_app.host, WM_NOTICE);
    else if (!(s.bar && s.notifyFeishu) && g_app.feishu)
        g_app.feishu.reset();
}

// Desktop icons clear of where the bar may be, on each display it may come to.
void ApplyDesktopIcons(const Settings& s, const std::vector<DisplayInfo>& displays)
{
    std::vector<RECT> blocked;
    if (s.bar && s.desktopIconsAvoid) {
        const HMONITOR fixed = s.dockDisplayMode == L"fixed" ? ResolveDisplay(displays, s.dockDisplay) : nullptr;
        for (const DisplayInfo& d : displays) {
            if ((s.dockDisplayMode == L"primary" && !d.primary) || (fixed && d.monitor != fixed))
                continue;
            UINT dpi = 96, dpiY = 96;
            GetDpiForMonitor(d.monitor, MDT_EFFECTIVE_DPI, &dpi, &dpiY);
            blocked.push_back(BarFootprint(ParseBarEdge(s.barEdge), d.bounds, float(dpi) / 96.f, s.height, s.margin, s.autoWidth, s.width));
        }
    }
    if (blocked.empty() && !g_app.desktopIcons)
        return;
    if (!g_app.desktopIcons)
        g_app.desktopIcons = std::make_unique<DesktopIconAvoider>();
    g_app.desktopIcons->Set(std::move(blocked));
}

void ApplyDesktopAndSystemSettings(const Settings& s)
{
    const auto& displays = CachedDisplays();
    const HMONITOR desktop = ResolveDisplay(displays, s.desktopDisplay);
    g_app.widgets->SetMonitor(desktop);
    g_app.widgets->SetOnRight(s.widgetsOnRight);
    SetUserGames(s.stageExcluded);
    Settings stageSettings = s;
    stageSettings.stageManager = g_app.userSettings.stageManager;
    g_app.stage->ApplySettings(stageSettings, displays, g_app.gamePause.paused);
    g_app.widgets->SetStageSide(g_app.stage->StageSideOnMonitor(desktop));
    const GenieTiming gt = GenieTimingForSpeed(s.genieSpeed);
    g_app.genie->SetTiming(gt.flightMs, gt.dissolveMs);
    g_app.genie->SetEnabled(s.genieMinimize && s.bar);
    g_app.preview->SetPeek(s.windowPeek);
    g_app.control->SetStage(g_app.userSettings.stageManager, s.stageOnRight);
    g_app.control->SetModules(s.controlRows, s.controlButtonSize);
    g_app.widgets->SetMaterial(s.widgetMaterial == L"dusk"  ? WidgetMaterial::Dusk :
                               s.widgetMaterial == L"color" ? WidgetMaterial::Color :
                                                              WidgetMaterial::Glass);
    WidgetLocationConfig widgetLoc;
    widgetLoc.manual = s.widgetLocationMode == L"manual";
    widgetLoc.country = s.widgetLocationCountry;
    widgetLoc.region = s.widgetLocationRegion;
    widgetLoc.city = s.widgetLocationCity;
    widgetLoc.coords = s.widgetLocationCoords;
    widgetLoc.timezone = s.widgetLocationTimezone;
    g_app.widgets->SetLocation(widgetLoc);
    g_app.widgets->SetEnabled(s.widgets);
    g_app.widgetsOn = s.widgets;
    ApplyDesktopIcons(s, displays);

    const bool keyStart = s.bar && s.winKeyStart && !LowIntegrity(), keyNumbers = s.bar && s.winNumbers && !LowIntegrity();
    if (keyStart != g_app.winKeyStart || keyNumbers != g_app.winNumbers || bool(g_app.winKey) != (keyStart || keyNumbers)) {
        g_app.winKey.reset();
        if (keyStart || keyNumbers) {
            g_app.winKey = std::make_unique<WinKey>(g_app.host, WM_WIN_KEY, keyStart, keyNumbers);
            if (g_app.start)
                g_app.winKey->SetStartMenuOpen(g_app.start->Visible());
        }
        g_app.winKeyStart = keyStart;
        g_app.winNumbers = keyNumbers;
    }
    ApplyShellSettings(s);
    SyncRemoteVisibility(s.remoteVisible);
}

Messenger ItemMessenger(const TaskItem& t, const PinnedApp& pin, std::wstring& exeLower)
{
    exeLower = FoldCase(pin.path);
    if (!exeLower.empty()) {
        if (const Messenger m = MessengerOfProgram(exeLower); m != Messenger::None)
            return m;
    }
    const std::wstring aumid = FoldCase(!pin.aumid.empty() ? pin.aumid : t.key);
    if (!aumid.empty()) {
        if (const Messenger m = MessengerOfNotice(L"windows", t.name, aumid); m != Messenger::None)
            return m;
        if (aumid.find(L"tencentqq") != std::wstring::npos || aumid.find(L".qq") != std::wstring::npos || aumid.find(L"qqdesktop") != std::wstring::npos ||
            aumid.find(L"qqnt") != std::wstring::npos)
            return Messenger::QQ;
    }
    return Messenger::None;
}

void CALLBACK GameProcessExited(PVOID context, BOOLEAN)
{
    if (auto* host = static_cast<HWND>(context))
        PostMessageW(host, WM_GAME_WATCH, 0, 0);
}

void WatchGameProcess(std::uint32_t pid)
{
    if (pid == 0) {
        ClearGamePauseWatch();
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (g_app.gameWatchPid != pid || !g_app.gameProcess) {
        if (!ShouldAttemptGameProcessOpen(g_app.gameWatchPoll, g_app.gameWatchPid, g_app.gameProcess != nullptr, pid))
            return;
        ClearGamePauseWatch();
        HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
        if (!h) {
            const DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED) {
                g_app.gameWatchPoll.deniedPid = pid;
                g_app.gameWatchPoll.lastPollAt = now;
            }
            Log(L"game-pause: cannot open pid %lu for wait (err=%lu); polling on timer", static_cast<unsigned long>(pid), err);
            return;
        }
        g_app.gameWatchPid = pid;
        g_app.gameProcess = h;
    }
    if (!ShouldAttemptGameWaitRegister(g_app.gameWatchPoll, g_app.gameWatchPid, g_app.gameProcess != nullptr, g_app.gameWait != nullptr, pid, now))
        return;
    if (!RegisterWaitForSingleObject(&g_app.gameWait, g_app.gameProcess, GameProcessExited, g_app.host, INFINITE, WT_EXECUTEONLYONCE)) {
        g_app.gameWatchPoll.waitFailedPid = pid;
        g_app.gameWatchPoll.lastWaitRetryAt = now;
        Log(L"game-pause: RegisterWaitForSingleObject failed for pid %lu (err=%lu); retaining handle for polling", static_cast<unsigned long>(pid),
            GetLastError());
        return;
    }
    g_app.gameWatchPoll.waitFailedPid = 0;
    g_app.gameWatchPoll.lastWaitRetryAt = 0;
}

std::vector<HWND> CollectTrackedWindows(const std::vector<TaskItem>* allTasks = nullptr)
{
    std::vector<HWND> windows;
    if (allTasks) {
        for (const TaskItem& item : *allTasks)
            windows.insert(windows.end(), item.windows.begin(), item.windows.end());
        return windows;
    }
    if (!g_app.tasks)
        return windows;
    for (const TaskItem& item : g_app.tasks->Snapshot(true))
        windows.insert(windows.end(), item.windows.begin(), item.windows.end());
    return windows;
}

GamePauseStep StepAndWatchGamePause(bool manualResume, bool fromTimer, const std::vector<TaskItem>* allTasks = nullptr)
{
    const bool enabled = g_app.userSettings.pauseDuringGames;
    const ULONGLONG now = GetTickCount64();
    bool watchedAlive = false;
    if (g_app.gamePause.gamePid != 0) {
        if (ShouldPollGamePidLiveness(g_app.gameWatchPoll, g_app.gamePause.gamePid, g_app.gameProcess != nullptr, fromTimer, manualResume, now)) {
            if (g_app.gameWatchPoll.deniedPid == g_app.gamePause.gamePid)
                g_app.gameWatchPoll.lastPollAt = now;
            watchedAlive = IsProcessAlive(g_app.gamePause.gamePid, g_app.gameProcess);
        } else {
            watchedAlive = true;
        }
    }
    const bool skipScan = g_app.gamePause.paused && !manualResume && watchedAlive;
    const std::uint32_t detectedPid = (enabled && !skipScan) ? FindRunningGamePid(CollectTrackedWindows(allTasks)) : 0;
    const GamePauseStep step = StepGamePause(g_app.gamePause, enabled, detectedPid, watchedAlive, manualResume);
    if (step.watchProcess)
        WatchGameProcess(step.watchPid);
    else
        ClearGamePauseWatch();
    return step;
}

void PrepareForGamePauseTransition()
{
    CloseBarPopups();
    if (g_app.notes)
        g_app.notes->DismissPopup();
    if (g_app.winKey)
        g_app.winKey->SetStartMenuOpen(false);
}

struct ScopedFlag {
    bool& flag;
    bool active = false;
    explicit ScopedFlag(bool& f) : flag(f), active(!f)
    {
        if (active)
            flag = true;
    }
    ~ScopedFlag()
    {
        if (active)
            flag = false;
    }
    ScopedFlag(const ScopedFlag&) = delete;
    ScopedFlag& operator=(const ScopedFlag&) = delete;
};

void FinishGamePauseResume()
{
    UpdateStatus();
    if (g_app.tasks && g_app.bar) {
        const std::vector<TaskItem> items = BarItems();
        ForBars([&](Bar& bar) { bar.SetItems(items); });
    }
    if (g_app.host)
        PostMessageW(g_app.host, WM_UPDATE_READY, 0, 0);
}

void ApplyEffectiveSettings(const Settings& s, bool refreshDisplays)
{
    if (SetLanguage(s.language)) {
        if (g_app.widgets)
            g_app.widgets->ReloadLanguage();
        if (g_app.menuBar)
            g_app.menuBar->ReloadLanguage();
    }
    ApplyImeSettings(s);
    const bool badgesChanged = g_app.displaySettings.barBadges != s.barBadges;
    g_app.desktopDisplay = s.desktopDisplay;
    g_app.displaySettings = s;
    Theme::SetGlass(s.tint, s.transparency);
    const float radius = float(std::clamp(s.cornerRadius, 8.0, std::max(8.0, s.height / 2)));
    g_app.start->SetRadius(radius), g_app.trayPanel->SetRadius(radius), g_app.extras->Apply(s, radius);
    g_app.control->SetRadius(radius), g_app.control->SetBarHeight(float(s.height));
    g_app.calendar->SetRadius(radius), g_app.calendar->SetBarHeight(float(s.height));
    g_app.start->SetBarHeight(float(s.height)), g_app.start->SetShowTray(s.startTray), g_app.start->SetShowStatus(s.startStatus);
    g_app.start->SetHideLabels(s.startHideLabels);
    g_app.start->SetCentered(s.startCentered), g_app.start->SetPreferredSize(s.startSize), g_app.start->SetPreferredIcon(s.startIcon);
    g_app.notes->SetRadius(radius), g_app.notes->SetOptions(s.notifyTimeout, s.notifyHideBody, s.notifyPlacement, s.notifyFullscreen, s.notifyAlways);
    ApplyNotificationSources(s, badgesChanged);
    g_app.tasks->SetPins(s.pins.value_or(std::vector<PinnedApp>{}));
    g_app.tasks->SetShowRunning(s.showRunning);
    ApplyDesktopAndSystemSettings(s);
    SyncDisplayBars(s, refreshDisplays);
    if (g_app.menuBar) {
        WeatherLocationOverride weatherLoc;
        weatherLoc.manual = s.widgetLocationMode == L"manual";
        weatherLoc.country = s.widgetLocationCountry;
        weatherLoc.region = s.widgetLocationRegion;
        weatherLoc.city = s.widgetLocationCity;
        double lat = 0, lon = 0;
        if (ParseWeatherCoords(s.widgetLocationCoords, lat, lon)) {
            weatherLoc.lat = lat;
            weatherLoc.lon = lon;
        }
        g_app.menuBar->SetWeatherLocation(weatherLoc);
        if (refreshDisplays)
            g_app.menuBar->RefreshDisplays();
        g_app.menuBar->Apply(s.menuBar, ParseMenuBarStyle(s.menuBarStyle), s.menuBarItems, s.menuBarApps);
    }
    if (g_app.barOn != s.bar) {
        g_app.barOn = s.bar;
        if (!s.bar)
            CloseBarPopups();
        ForBars([&](Bar& bar) { bar.SetVisible(s.bar); });
        Log(L"modules: bar %s", s.bar ? L"on" : L"off");
    }
    if (refreshDisplays)
        UpdateDesktopMonitor(true);
}

} // namespace

void SyncRemoteVisibility(bool forced)
{
    const bool visible = forced || RemoteHostPresent();
    if (visible == RemoteVisible())
        return;
    SetRemoteVisible(visible);
    RefreshCaptureExclusion();
    if (g_app.bar)
        ForBars([](Bar& bar) { bar.WakeRender(); });
    Log(L"core: remote capture visibility %s (%s)", visible ? L"on" : L"off", forced ? L"manual" : L"automatic");
}

const std::vector<DisplayInfo>& CachedDisplays(bool refresh)
{
    if (refresh || g_app.cachedDisplays.empty())
        g_app.cachedDisplays = ConnectedDisplays();
    return g_app.cachedDisplays;
}

void InvalidateCachedDisplays() { g_app.cachedDisplays.clear(); }

std::wstring_view StripTaskKeyPid(std::wstring_view key)
{
    const size_t pos = key.rfind(L"#pid:");
    if (pos == std::wstring_view::npos || pos + 5 >= key.size())
        return key;
    for (size_t i = pos + 5; i < key.size(); ++i)
        if (key[i] < L'0' || key[i] > L'9')
            return key;
    return key.substr(0, pos);
}

DWORD ParseTaskKeyPid(std::wstring_view key)
{
    const size_t pos = key.rfind(L"#pid:");
    if (pos == std::wstring_view::npos || pos + 5 >= key.size())
        return 0;
    DWORD pid = 0;
    for (size_t i = pos + 5; i < key.size(); ++i) {
        if (key[i] < L'0' || key[i] > L'9')
            return 0;
        pid = pid * 10 + DWORD(key[i] - L'0');
    }
    return pid;
}

void ClearGamePauseWatch()
{
    if (g_app.gameWait) {
        UnregisterWaitEx(g_app.gameWait, INVALID_HANDLE_VALUE);
        g_app.gameWait = nullptr;
    }
    if (g_app.gameProcess) {
        CloseHandle(g_app.gameProcess);
        g_app.gameProcess = nullptr;
    }
    g_app.gameWatchPid = 0;
    g_app.gameWatchPoll = {};
}

bool AnyDisplayGameInFront()
{
    return std::ranges::any_of(CachedDisplays(), [](const DisplayInfo& d) { return d.monitor && GameInFront(d.monitor); });
}

void SyncDesktopBackdropPause()
{
    if (!g_app.bar || !g_app.displaysReady)
        return;
    const bool paused = g_app.gamePause.paused || AnyDisplayGameInFront();
    ForBars([paused](Bar& bar) { bar.SetDesktopBackdropPaused(paused); });
}

void SyncGamePause(bool manualResume, bool fromTimer, const std::vector<TaskItem>* allTasks)
{
    if (!g_app.displaysReady || g_app.gamePauseUpdating)
        return;
    SyncDesktopBackdropPause();
    if (!manualResume && !g_app.userSettings.pauseDuringGames && !g_app.gamePause.paused && !g_app.gamePause.manualResumePending &&
        g_app.gamePause.gamePid == 0)
        return;

    const GamePauseStep step = StepAndWatchGamePause(manualResume, fromTimer, allTasks);
    if (step.action == GamePauseAction::None)
        return;

    ScopedFlag updating(g_app.gamePauseUpdating);
    if (step.action == GamePauseAction::EnterPause) {
        Log(L"game-pause: pausing Atrium for game pid %lu", static_cast<unsigned long>(g_app.gamePause.gamePid));
        PrepareForGamePauseTransition();
        ApplyEffectiveSettings(EffectiveSettingsForRuntime(g_app.userSettings, g_app.gamePause), false);
    } else {
        const bool refresh = g_app.displayChangedWhilePaused;
        g_app.displayChangedWhilePaused = false;
        Log(L"game-pause: resuming Atrium%s", manualResume ? L" (manual)" : L" (game exited)");
        ApplyEffectiveSettings(EffectiveSettingsForRuntime(g_app.userSettings, g_app.gamePause), refresh);
        FinishGamePauseResume();
    }
    SyncDesktopBackdropPause();
}

void ResumeFromGamePause() { SyncGamePause(true); }

void ApplyShellSettings(const Settings& s)
{
    const bool wantTrayHost = s.trayHost && g_app.shellReady;
    const bool wantHideTaskbar = s.bar && s.hideTaskbar && g_app.shellReady;
    const ShellTrayHostOrder trayOrder = PlanShellTrayHostOrder(wantTrayHost);
    const bool hadActiveOrUnconfirmedHost = g_app.tray && (g_app.tray->Hosting() || !g_app.tray->HostingSynced(false));
    TrayStopHandoffDecision handoff{};
    if (trayOrder.stopBeforeChrome) {
        ApplyTrayHostSetting(g_app.tray.get(), false);
        const bool traySyncedOff = !g_app.tray || g_app.tray->HostingSynced(false);
        handoff = EvaluateTrayStopHandoff(g_app.trayStopHandoff, wantTrayHost, wantHideTaskbar, traySyncedOff, hadActiveOrUnconfirmedHost, GetTickCount64());
        if (handoff.justTimedOut)
            Log(L"tray host: timed out waiting for desktop agent stop; continuing low-frequency retries");
    } else {
        EvaluateTrayStopHandoff(g_app.trayStopHandoff, wantTrayHost, wantHideTaskbar, true, false, GetTickCount64());
    }
    if (g_app.chrome) {
        g_app.chrome->SetTaskbarClear(s.hideTaskbarKeepWindow);
        if (wantHideTaskbar || handoff.allowShowTaskbar)
            g_app.chrome->SetTaskbarHidden(wantHideTaskbar);
        const bool hideBanners = s.bar && s.hideBanners && (s.notifyListener || s.notifyQQ) && g_app.listener && g_app.listener->AccessAllowed();
        g_app.chrome->SetBannersHidden(hideBanners);
        if ((s.bar && (s.hideTaskbar || hideBanners)) || s.trayHost)
            EnsureGuard(g_app.guard);
    }
    if (g_app.host && handoff.refreshTrayIcon)
        AddTrayIcon();
    if (trayOrder.startAfterChrome)
        ApplyTrayHostSetting(g_app.tray.get(), true);
}

// Applies settings to the bar and the task model.
void ApplySettings(const Settings& s)
{
    ScopedFlag updating(g_app.gamePauseUpdating);
    g_app.userSettings = s;
    SetUserGames(s.stageExcluded);
    const GamePauseStep step = StepAndWatchGamePause(false, false);
    if (step.action == GamePauseAction::EnterPause) {
        Log(L"game-pause: pausing Atrium for game pid %lu", static_cast<unsigned long>(g_app.gamePause.gamePid));
        PrepareForGamePauseTransition();
    } else if (step.action == GamePauseAction::ExitPause) {
        Log(L"game-pause: resuming Atrium (settings)");
    }
    const bool refresh = !g_app.gamePause.paused && g_app.displayChangedWhilePaused;
    if (!g_app.gamePause.paused)
        g_app.displayChangedWhilePaused = false;
    ApplyEffectiveSettings(EffectiveSettingsForRuntime(g_app.userSettings, g_app.gamePause), refresh);
    if (step.action == GamePauseAction::ExitPause)
        FinishGamePauseResume();
}

// A popup of the bar's is open: the notification cards keep clear of it.
bool BarPopupOpen()
{
    return g_app.start->Visible() || g_app.trayPanel->Visible() || g_app.control->Visible() || g_app.calendar->Visible() || g_app.extras->AnyPopupVisible();
}

void CloseBarPopups()
{
    g_app.extras->ClosePopups();
    g_app.start->Close(false);
    g_app.trayPanel->Close();
    g_app.control->Close();
    g_app.calendar->Close();
    g_app.menu->Close();
    g_app.preview->Close();
    if (g_app.notes->CenterVisible())
        g_app.notes->ToggleCenter();
}

void ConfigureBar(Bar& bar)
{
    bar.onInteract = [&bar] {
        if (g_app.activeBar == &bar)
            return;
        CloseBarPopups();
        g_app.activeBar = &bar;
        g_app.switchedBarAt = GetTickCount64();
        g_app.notes->PanelsChanged();
    };
    bar.iconProvider = [](const std::wstring& key, int px) { return g_app.tasks->Icon(key, px); };
    bar.onActivate = [&bar](const std::wstring& key) { g_app.tasks->Activate(key, bar.TaskMonitor()); };
    bar.onLaunch = [](const std::wstring& key) { g_app.tasks->Launch(key); };
    bar.audioTargets = [](const std::wstring& key) { return g_app.tasks->AudioTargets(key); };
    bar.onAppAudioChanged = [] {
        if (g_app.control)
            g_app.control->AudioChanged();
    };
    bar.onItemMenu = ShowItemMenu;
    bar.onClockClick = ToggleCalendar;
    bar.onReorder = Reorder;
    bar.onOverflow = ShowOverflow;
    bar.onStartClick = ToggleStart;
    bar.onStartMenu = ShowStartMenu;
    bar.onNotifyClick = [](RECT) { g_app.notes->ToggleCenter(); };
    bar.onTrayClick = ToggleTray;
    bar.onDesktopClick = [] { SendWinShortcut('D'); }; // the system's Show Desktop: a second click brings the windows back
    bar.onStatusClick = ToggleControl;
    g_app.extras->ConfigureBar(bar);
    bar.onImeClick = ToggleIme;
    if (!g_app.imeWatch.State().Empty())
        bar.SetIme(ImeGlyph(g_app.imeWatch.State()));
    bar.keepShown = [&bar] { return g_app.activeBar == &bar && (BarPopupOpen() || g_app.notes->CenterVisible() || g_app.menu->Visible()); };
    bar.onStatusWheel = [](int notches) {
        AdjustVolume(2 * notches);
        UpdateStatus();
    };
    bar.onFileDragHover = [](const std::wstring& key) { g_app.tasks->Show(key); };
    bar.canOpenFiles = [](const std::wstring& key) { return g_app.tasks->CanOpenFiles(key); };
    bar.onDropFiles = [](const std::wstring& key, const std::vector<std::wstring>& files) { g_app.tasks->OpenFiles(key, files); };
    bar.onContextMenu = ShowMenu;
    bar.onPreview = [&bar](const std::wstring& key, const std::vector<HWND>& windows, POINT anchor) {
        g_app.preview->Show(key, windows, anchor, bar.BarRect(), g_app.tasks->Icon(key, 64));
    };
    bar.onPreviewLeave = [&bar] {
        if (g_app.activeBar == &bar)
            g_app.preview->Leave();
    };
    bar.onPreviewClose = [&bar] {
        if (g_app.activeBar == &bar)
            g_app.preview->Close();
    };
    bar.previewOpen = [&bar] { return g_app.activeBar == &bar && g_app.preview->Visible(); };
    bar.onMonitorChanged = [&bar] {
        if (g_app.activeBar == &bar) {
            CloseBarPopups();
            g_app.notes->PanelsChanged();
        }
    };
    bar.onItemsChanged = [&bar] {
        if (g_app.activeBar == &bar)
            g_app.preview->Refresh(bar.Items());
    };
    bar.onCloseRequest = [] { PostMessageW(g_app.host, WM_CLOSE, 0, 0); };
    bar.onDropLayoutChanged = [] { SyncDesktopDropBars(); };
}

std::vector<DWORD> TaskItemPids(const TaskItem& t)
{
    std::vector<DWORD> pids;
    auto addPid = [&](DWORD pid) {
        if (pid != 0 && std::ranges::find(pids, pid) == pids.end())
            pids.push_back(pid);
    };
    addPid(ParseTaskKeyPid(t.key));
    addPid(t.pid);
    for (HWND hw : t.windows) {
        DWORD pid = 0;
        if (GetWindowThreadProcessId(hw, &pid))
            addPid(pid);
    }
    return pids;
}

bool ContainsPid(const std::vector<DWORD>& pids, DWORD pid) { return std::ranges::find(pids, pid) != pids.end(); }

int WeChatBadgeForItem(const std::vector<DWORD>& pids, const std::vector<DWORD>& otherWeChatPids, bool claimUnclaimed, bool wechatLive, int wechatUnread)
{
    int total = 0;
    std::set<DWORD> summed;
    for (DWORD pid : pids) {
        summed.insert(pid);
        total += (g_app.wechat && g_app.wechat->ReadingPid(pid)) ? g_app.wechat->UnreadForPid(pid) : g_app.messengerBadges.ExactCount(Messenger::WeChat, pid);
    }
    if (!claimUnclaimed)
        return total;
    auto unclaimed = [&](DWORD pid) { return pid != 0 && !summed.contains(pid) && !ContainsPid(otherWeChatPids, pid); };
    if (g_app.wechat) {
        for (const auto& [pid, cnt] : g_app.wechat->UnreadSnapshot())
            if (unclaimed(pid) && summed.insert(pid).second)
                total += cnt;
    } else if (pids.empty() && wechatLive) {
        total += wechatUnread;
    }
    for (DWORD pid : g_app.messengerBadges.Pids(Messenger::WeChat))
        if (unclaimed(pid) && summed.insert(pid).second && !(g_app.wechat && g_app.wechat->ReadingPid(pid)))
            total += g_app.messengerBadges.ExactCount(Messenger::WeChat, pid);
    return total + g_app.messengerBadges.ExactCount(Messenger::WeChat, 0);
}

int MessengerBadgeForItem(Messenger messenger, const std::vector<DWORD>& pids, const std::vector<DWORD>& allMessengerPids, bool claimUnclaimed)
{
    if (pids.empty())
        return claimUnclaimed ? g_app.messengerBadges.Count(messenger) : 0;
    int total = 0;
    for (DWORD pid : pids)
        total += g_app.messengerBadges.ExactCount(messenger, pid);
    if (claimUnclaimed) {
        for (DWORD pid : g_app.messengerBadges.Pids(messenger))
            if (pid != 0 && !ContainsPid(allMessengerPids, pid))
                total += g_app.messengerBadges.ExactCount(messenger, pid);
        total += g_app.messengerBadges.ExactCount(messenger, 0);
    }
    return total;
}

bool FlashMatchesMessengerItem(const FlashingTrayIcon& f, Messenger messenger, const std::wstring& exe, const std::vector<DWORD>& itemPids,
                               const std::vector<DWORD>& allMessengerPids)
{
    const bool sameProgram = (!exe.empty() && f.exe == exe) || (messenger != Messenger::None && MessengerOfProgram(f.exe) == messenger);
    if (!sameProgram)
        return false;
    if (f.pid != 0) {
        if (!itemPids.empty())
            return ContainsPid(itemPids, f.pid);
        return !ContainsPid(allMessengerPids, f.pid);
    }
    return allMessengerPids.size() <= itemPids.size();
}

void ApplyBarItemStatus(TaskItem& t, Messenger messenger, const std::wstring& exe, const std::vector<DWORD>& itemPids,
                        const std::vector<FlashingTrayIcon>& flashing, bool badgesOn, bool wechatLive, int wechatUnread,
                        const std::vector<DWORD>& allMessengerPids, bool claimUnclaimed)
{
    if (!t.attention && !flashing.empty()) {
        for (const FlashingTrayIcon& f : flashing)
            if (FlashMatchesMessengerItem(f, messenger, exe, itemPids, allMessengerPids)) {
                t.attention = true;
                break;
            }
    }
    if (!badgesOn || messenger == Messenger::None)
        return;
    int msgBadge = 0;
    if (messenger != Messenger::WeChat) {
        msgBadge = MessengerBadgeForItem(messenger, itemPids, allMessengerPids, claimUnclaimed);
    } else {
        std::vector<DWORD> otherPids = allMessengerPids;
        for (DWORD pid : itemPids)
            std::erase(otherPids, pid);
        msgBadge = WeChatBadgeForItem(itemPids, otherPids, claimUnclaimed, wechatLive, wechatUnread);
    }
    if (msgBadge > 0)
        t.badge = std::max(t.badge, msgBadge);
}

int BadgeCountForAppItem(const TaskItem& item, const PinnedApp& pin)
{
    BadgeApp ba = BadgeAppOfKeyOrPin(item.key, pin.path, pin.aumid);
    if (ba == BadgeApp::None && !item.windows.empty())
        ba = BadgeAppOfWindow(item.windows.front());
    return ba != BadgeApp::None ? g_app.appBadges.Count(ba) : 0;
}

namespace {

std::vector<TaskItem> SelectBaseBarItems(const std::vector<TaskItem>* allTasks, bool badgesOn)
{
    std::vector<TaskItem> items;
    if (allTasks) {
        if (g_app.displaySettings.showRunning) {
            items = *allTasks;
        } else {
            for (const TaskItem& t : *allTasks)
                if (t.pinned)
                    items.push_back(t);
        }
    } else {
        items = g_app.tasks->Snapshot();
    }
    if (!badgesOn) {
        for (TaskItem& t : items)
            t.badge = 0;
    }
    return items;
}

void ApplyAllBarBadges(std::vector<TaskItem>& items, const std::vector<FlashingTrayIcon>& flashing, bool badgesOn, bool wechatLive, int wechatUnread,
                       bool anyAppBadges)
{
    std::map<Messenger, std::vector<DWORD>> messengerPids;
    std::map<Messenger, size_t> unclaimedOwner;
    struct Meta {
        Messenger messenger = Messenger::None;
        std::wstring exe;
        std::vector<DWORD> pids;
    };
    std::vector<Meta> itemMeta;
    itemMeta.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const PinnedApp pin = g_app.tasks->PinFor(items[i].key);
        if (anyAppBadges)
            items[i].badge = std::max(items[i].badge, BadgeCountForAppItem(items[i], pin));
        std::wstring exe;
        const Messenger messenger = ItemMessenger(items[i], pin, exe);
        std::vector<DWORD> pids = TaskItemPids(items[i]);
        if (messenger != Messenger::None) {
            auto& bucket = messengerPids[messenger];
            for (DWORD pid : pids)
                if (!ContainsPid(bucket, pid))
                    bucket.push_back(pid);
            if (!unclaimedOwner.contains(messenger) || (!pids.empty() && itemMeta[unclaimedOwner[messenger]].pids.empty()))
                unclaimedOwner[messenger] = i;
        }
        itemMeta.push_back({messenger, std::move(exe), std::move(pids)});
    }
    static const std::vector<DWORD> kNoPids;
    for (size_t i = 0; i < items.size(); ++i) {
        const Messenger m = itemMeta[i].messenger;
        const auto pidsIt = messengerPids.find(m);
        const auto ownerIt = unclaimedOwner.find(m);
        const bool claimUnclaimed = (ownerIt != unclaimedOwner.end() && ownerIt->second == i);
        ApplyBarItemStatus(items[i], m, itemMeta[i].exe, itemMeta[i].pids, flashing, badgesOn, wechatLive, wechatUnread,
                           pidsIt != messengerPids.end() ? pidsIt->second : kNoPids, claimUnclaimed);
    }
}

} // namespace

// The bar's items, lit for attention also where an app's tray icon flashes (QQ and WeChat flash
// theirs for a new message while they sit in the tray, with no window to flash).
std::vector<TaskItem> BarItems(const std::vector<TaskItem>* allTasks)
{
    const bool badgesOn = g_app.displaySettings.barBadges;
    std::vector<TaskItem> items = SelectBaseBarItems(allTasks, badgesOn);
    const std::vector<FlashingTrayIcon> flashing = g_app.tray ? g_app.tray->FlashingIcons() : std::vector<FlashingTrayIcon>{};
    const bool wechatLive = badgesOn && g_app.wechat && g_app.wechat->Reading();
    const int wechatUnread = wechatLive ? g_app.wechat->Unread() : 0;
    const bool anyMessengerBadges =
        badgesOn &&
        (wechatUnread > 0 || std::ranges::any_of(std::array{Messenger::WeChat, Messenger::QQ, Messenger::Feishu, Messenger::WeCom, Messenger::DingTalk},
                                                 [](Messenger m) { return g_app.messengerBadges.Count(m) > 0; }));
    const bool anyAppBadges = badgesOn && g_app.appBadges.Any();
    if (flashing.empty() && !anyMessengerBadges && !anyAppBadges)
        return items;
    ApplyAllBarBadges(items, flashing, badgesOn, wechatLive, wechatUnread, anyAppBadges);
    return items;
}

void SyncDisplayBars(const Settings& settings, bool refresh, bool workAreaOnly)
{
    const auto& displays = CachedDisplays(refresh);
    // Keep existing renderers when changing appearance; only retire disconnected or unused bars.
    const bool all = settings.bar && settings.dockDisplayMode == L"all";
    std::vector<std::unique_ptr<Bar>> retired;
    bool closeActive = false;
    std::erase_if(g_app.secondaryBars, [&](auto& bar) {
        if (all && std::ranges::any_of(displays, [&](const DisplayInfo& d) { return !d.primary && d.id == bar->DisplayOverride(); }))
            return false;
        if (g_app.activeBar == bar.get())
            g_app.activeBar = g_app.bar.get(), closeActive = true;
        retired.push_back(std::move(bar));
        return true;
    });
    if (closeActive)
        CloseBarPopups();
    for (const auto& bar : retired)
        g_app.extras->OnBarRetiring(bar.get());
    std::ranges::for_each(retired, [](const auto& bar) { bar->SetVisible(false), bar->DetachInput(), bar->SignalStopRendering(); });
    const size_t beforeSlow = g_app.drainingBars.size();
    CollectSlowWithinDeadline(retired, g_app.drainingBars, 200, [](const auto& bar, DWORD ms) { return bar->WaitStopRendering(ms); });
    if (g_app.drainingBars.size() > beforeSlow)
        Log(L"core: %zu secondary display renderer(s) slow during removal; draining", g_app.drainingBars.size() - beforeSlow);
    if (all)
        for (const DisplayInfo& display : displays) {
            if (display.primary || std::ranges::any_of(g_app.secondaryBars, [&](const auto& bar) { return bar->DisplayOverride() == display.id; }))
                continue;
            auto bar = std::make_unique<Bar>(g_app.instance, g_app.capturable, display.id);
            ConfigureBar(*bar);
            bar->Apply(settings);
            bar->SetStatus(g_app.lastStatus);
            bar->SetUnread(g_app.notes->Unread()), bar->SetDoNotDisturb(g_app.notes->DoNotDisturb());
            g_app.secondaryBars.push_back(std::move(bar));
        }
    const auto items = BarItems();
    ForBars([&](Bar& bar) {
        if (refresh)
            bar.RefreshDisplays(workAreaOnly);
        bar.Apply(settings);
        bar.SetItems(items);
        bar.SetVisible(settings.bar);
    });
    SyncDesktopBackdropPause();
    const BarEdge edge = ParseBarEdge(settings.barEdge);
    g_app.widgets->SetBarEdge(edge);
    g_app.stage->SetBarEdge(edge);
    g_app.notes->PanelsChanged();
    SyncDesktopDropBars();
}

void SyncDesktopDropBars()
{
    if (!g_app.desktopAgent || !g_app.bar || g_app.desktopAgentStopping.load())
        return;
    std::vector<AgentBarRect> bars;
    ForBars([&](Bar& bar) {
        const RECT r = bar.DropBarRect();
        if (!IsRectEmpty(&r))
            bars.push_back({bar.DropBarId(), r, true});
    });
    g_app.desktopAgent->SyncDropBars(bars);
}

void UpdateDesktopMonitor(bool notify)
{
    const auto& displays = CachedDisplays();
    const HMONITOR desktop = ResolveDisplay(displays, g_app.desktopDisplay);
    g_app.widgets->SetMonitor(desktop, true);
    g_app.stage->SyncDisplays(displays, true);
    g_app.widgets->SetStageSide(g_app.stage->StageSideOnMonitor(desktop));
    if (notify)
        g_app.notes->PanelsChanged();
}

} // namespace atrium
