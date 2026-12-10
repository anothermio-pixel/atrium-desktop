#include "ui/menu_bar.h"

#include "localization.h"
#include "log.h"
#include "render/capture.h"
#include "shell/displays.h"
#include "shell/games.h"
#include "shell/radios.h"
#include "shell/shell_icon.h"
#include "shell/shell_taskbar.h"
#include "shell/tray_model.h"

#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <iterator>

namespace atrium {

namespace {

constexpr UINT_PTR kClockTimer = 0x4D31, kPointerTimer = 0x4D32, kTipTimer = 0x4D33, kRemoveRetryTimer = 0x4D34, kStackTimer = 0x4D35, kTrayTimer = 0x4D36;
constexpr UINT kPointerMs = 50, kRemoveRetryMs = 1000, kStackMs = 1000;
constexpr ULONGLONG kLeaveMs = 450;
constexpr DWORD kRadioEveryMs = 20000; // Bluetooth turned on or off elsewhere shows within this

MenuBar* g_menuBar = nullptr; // the WinEvent callback's

UINT AppBarNotice()
{
    static const UINT kNotice = RegisterWindowMessageW(L"Atrium.MenuBar.AppBar");
    return kNotice;
}

// Windows' taskbar and Start in light mode (Settings > Personalization > Colors), as the system style follows.
bool SystemUsesLight()
{
    DWORD v = 1, size = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr,
                 &v, &size);
    return v != 0;
}

D2D1_COLOR_F Rgba(uint32_t rgb, float a) { return D2D1::ColorF(rgb, a); }

bool AllowRaise(std::map<HWND, std::pair<int, ULONGLONG>>& raises, HWND target)
{
    const ULONGLONG now = GetTickCount64();
    for (auto it = raises.begin(); it != raises.end();)
        it = (now - it->second.second > 10000 || !IsWindow(it->first)) ? raises.erase(it) : std::next(it);
    auto& count = raises.try_emplace(target, 0, now).first->second;
    return ++count.first <= 4;
}

} // namespace

MenuBar::MenuBar(HINSTANCE instance) : surface_(instance, L"Atrium Menu Bar", false, 0)
{
    g_menuBar = this;
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite_.put()));
    surface_.SetGlassless(true);
    surface_.SetRadius(0);
    surface_.paint = [this](Canvas& c) { Paint(c); };
    surface_.message = [this](UINT m, WPARAM w, LPARAM l, LRESULT& r) { return Message(m, w, l, r); };

    // Non-activatable (WS_EX_NOACTIVATE), click-through tooltip for kept-app / multi-instance hover.
    tooltip_ = std::make_unique<Surface>(instance, L"Atrium MenuBar Tooltip", false, 6.f, false, true);
    tooltip_->SetGlassless(true);
    tooltip_->SetRadius(kTipRadius);
    tooltip_->paint = [this](Canvas& c) {
        const bool light = Look() == MenuBarStyle::Light;
        const D2D1_RECT_F bounds = D2D1::RectF(0, 0, hoverTipSize_.width, hoverTipSize_.height);
        const D2D1_COLOR_F bg = light ? Rgba(0xF6F6F6, 0.96f) : Rgba(0x282626, 0.96f);
        const D2D1_COLOR_F border = light ? Rgba(0x000000, 0.14f) : Rgba(0xFFFFFF, 0.18f);
        const D2D1_COLOR_F ink = light ? Rgba(0x000000, 0.88f) : Rgba(0xFFFFFF, 0.94f);
        c.halo = false;
        c.Fill(bounds, kTipRadius, bg);
        c.Stroke(bounds, kTipRadius, border, 1.f);
        c.Text(hoverTipText_, D2D1::RectF(kTipPadX, kTipPadY, bounds.right - kTipPadX, bounds.bottom - kTipPadY), kTipFontPx, ink, DWRITE_FONT_WEIGHT_NORMAL, 0,
               true);
    };
}

MenuBar::~MenuBar()
{
    if (surface_.Hwnd() && GetCapture() == surface_.Hwnd())
        ReleaseCapture();
    HideHoverTip();
    tooltip_.reset();
    StopRadios();
    StopIconThread();
    weatherSource_.reset();
    UnhookEvents();
    UpdateAppBar(false);
    if (g_menuBar == this)
        g_menuBar = nullptr;
}

void MenuBar::UnhookEvents()
{
    for (HWINEVENTHOOK& h : hooks_) {
        if (h) {
            UnhookWinEvent(h);
            h = nullptr;
        }
    }
}

void MenuBar::Apply(bool on, MenuBarStyle style, const std::vector<std::wstring>& items, const std::vector<PinnedApp>& apps)
{
    const bool appsChanged = apps != apps_;
    const bool changed = style != style_ || items != shownItems_ || appsChanged;
    style_ = style;
    if (style_ == MenuBarStyle::System)
        systemLight_ = SystemUsesLight();
    shownItems_ = items;
    if (appsChanged) {
        apps_ = apps;
        appIds_.clear();
        for (const PinnedApp& app : apps_)
            appIds_.push_back(appIdentity ? appIdentity(app) : std::pair<std::wstring, std::wstring>{});
        ForgetAppBitmaps();
        appIcons_.assign(apps_.size(), IconImage{});
        ++iconGen_;
        LoadAppIcons();
    }
    if (on && (on != on_ || changed) && SyncAppSlots()) {
        hover_ = pressed_ = -1;
        HideHoverTip();
        if (onTrayHover)
            onTrayHover(nullptr, {});
    }
    if (on == on_) {
        if (!on_ && (appBar_ || appBarRemovePending_))
            UpdateAppBar(false);
        if (on && changed) {
            UpdateSources();
            ApplyBackdrop();
            Layout();
            surface_.Invalidate();
        }
        return;
    }
    on_ = on;
    if (on) {
        KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
        appBarRemovePending_ = false;
        appBarRemoveRetries_ = 0;
        // A full-screen app coming to the front: the bar steps aside (UpdateShown).
        const DWORD evs[] = {EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MOVESIZEEND};
        for (int i = 0; i < 2; ++i)
            hooks_[i] = SetWinEventHook(evs[i], evs[i], nullptr, &MenuBar::ForegroundEvent, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        clock_ = Clock();
        UpdateSources();
        Place();
        ScheduleClockTimer();
        SetTimer(surface_.Hwnd(), kTrayTimer, 5000, nullptr);
        SetTimer(surface_.Hwnd(), kStackTimer, kStackMs, nullptr);
        Log(L"menubar: on (%s%s)", style_ == MenuBarStyle::System ? L"system, " : L"",
            Look() == MenuBarStyle::Dark        ? L"dark" :
            Look() == MenuBarStyle::Transparent ? L"transparent" :
                                                  L"light");
        return;
    }
    UnhookEvents();
    KillTimer(surface_.Hwnd(), kClockTimer);
    KillTimer(surface_.Hwnd(), kStackTimer);
    KillTimer(surface_.Hwnd(), kTrayTimer);
    KillTimer(surface_.Hwnd(), kPointerTimer);
    if (GetCapture() == surface_.Hwnd())
        ReleaseCapture();
    HideHoverTip();
    if (onTrayHover)
        onTrayHover(nullptr, {});
    steppedAside_ = revealed_ = false;
    edgeDwell_.Reset();
    leftAt_ = 0;
    hover_ = pressed_ = -1;
    tracking_ = false;
    raises_.clear();
    UpdateSources();
    UpdateAppBar(false);
    surface_.Hide(false);
    shown_ = false;
    Log(L"menubar: off");
}

void MenuBar::SetMusic(std::shared_ptr<MusicFeed> feed, bool shown, std::wstring tip)
{
    const bool relayout = shown != musicShown_;
    musicFeed_ = std::move(feed);
    musicShown_ = shown;
    musicTip_ = std::move(tip);
    if (!on_)
        return;
    if (relayout)
        Layout();
    UpdateHoverTip();
    surface_.Invalidate();
}

void MenuBar::WakeMusic()
{
    if (on_ && musicShown_ && Shows(L"nowplaying"))
        surface_.Invalidate();
}

bool MenuBar::Shows(const wchar_t* id) const { return std::ranges::find(shownItems_, id) != shownItems_.end(); }

// The forecast is fetched, and the radios read, only while the bar shows their entries.
void MenuBar::UpdateSources()
{
    const bool weather = on_ && Shows(L"weather");
    if (weather && !weatherSource_) {
        weatherSource_ = std::make_unique<WeatherSource>(surface_.Hwnd(), kMsgWeather);
        weatherSource_->SetLocation(weatherLocation_);
        weather_ = weatherSource_->Latest(); // the last one kept, until the first fetch
        weatherSource_->SetActive(true);
    } else if (!weather && weatherSource_) {
        weatherSource_.reset();
    }
    const bool radios = on_ && Shows(L"bluetooth");
    if (radios && !radioThread_.joinable()) {
        radioQuit_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        radioThread_ = std::thread([hwnd = surface_.Hwnd(), quit = radioQuit_] {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            do {
                const RadioState r = QueryRadios();
                PostMessageW(hwnd, kMsgRadio, r.btPresent, r.btOn);
            } while (WaitForSingleObject(quit, kRadioEveryMs) == WAIT_TIMEOUT);
            winrt::uninit_apartment();
        });
    } else if (!radios) {
        StopRadios();
    }
}

void MenuBar::StopIconThread()
{
    iconTargetGen_.fetch_add(1, std::memory_order_release);
    {
        std::lock_guard g(iconMutex_);
        iconShutdown_ = true;
        iconReq_.reset();
    }
    iconCv_.notify_all();
    if (iconThread_.joinable())
        iconThread_.join();
}

void MenuBar::RunIconWorker()
{
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    for (;;) {
        IconRequest req;
        {
            std::unique_lock lk(iconMutex_);
            iconCv_.wait(lk, [this] { return iconShutdown_ || iconReq_.has_value(); });
            if (iconShutdown_)
                break;
            req = std::move(*iconReq_);
            iconReq_.reset();
        }
        std::vector<IconImage> icons(req.names.size());
        for (size_t i = 0; i < req.names.size(); ++i) {
            if (iconTargetGen_.load(std::memory_order_acquire) != req.gen)
                break;
            LoadShellImage(req.names[i], req.px, icons[i]);
        }
        if (iconTargetGen_.load(std::memory_order_acquire) != req.gen)
            continue;
        bool notify = false;
        {
            std::lock_guard lk(iconMutex_);
            if (!iconShutdown_ && !iconReq_.has_value() && iconTargetGen_.load(std::memory_order_acquire) == req.gen) {
                pendingIconGen_ = req.gen;
                pendingIcons_ = std::move(icons);
                notify = (req.hwnd != nullptr);
            }
        }
        if (notify)
            PostMessageW(req.hwnd, kMsgIcons, WPARAM(req.gen), 0);
    }
    winrt::uninit_apartment();
}

// Read off the UI thread (the shell blocks), at the size the bar shows them on its display.
void MenuBar::LoadAppIcons()
{
    const unsigned gen = iconGen_;
    iconTargetGen_.store(gen, std::memory_order_release);
    {
        std::lock_guard g(iconMutex_);
        pendingIcons_.clear();
        pendingIconGen_ = 0;
        if (apps_.empty()) {
            iconReq_.reset();
            return;
        }
        std::vector<std::wstring> names;
        names.reserve(apps_.size());
        for (const PinnedApp& app : apps_)
            names.push_back(!app.path.empty() ? app.path : L"shell:AppsFolder\\" + app.aumid);
        const int px = std::max(16, int(std::lround(16 * scale_)));
        iconReq_ = IconRequest{gen, surface_.Hwnd(), px, std::move(names)};
        if (!iconThread_.joinable()) {
            iconShutdown_ = false;
            iconThread_ = std::thread([this] { RunIconWorker(); });
        }
    }
    iconCv_.notify_one();
}

void MenuBar::StopRadios()
{
    if (!radioThread_.joinable())
        return;
    SetEvent(radioQuit_);
    radioThread_.join();
    CloseHandle(radioQuit_);
    radioQuit_ = nullptr;
}

void MenuBar::RefreshDisplays()
{
    if (on_)
        Place();
    else if (appBar_ || appBarRemovePending_)
        UpdateAppBar(false);
}

void MenuBar::OnTaskbarCreated()
{
    if (!on_) {
        if (appBar_ || appBarRemovePending_)
            UpdateAppBar(false);
        return;
    }
    appBarNeedsReRegister_ = true;
    Place(true);
}

void MenuBar::SetStatus(const SystemStatus& status)
{
    if (status == status_)
        return;
    status_ = status;
    if (on_) {
        Layout();
        surface_.Invalidate();
    }
}

void MenuBar::SetIme(const std::wstring& glyph)
{
    if (glyph == ime_)
        return;
    ime_ = glyph;
    if (on_) {
        Layout();
        surface_.Invalidate();
    }
}

void MenuBar::WeatherChanged()
{
    if (weatherSource_)
        weather_ = weatherSource_->Latest();
    if (onWeatherChanged)
        onWeatherChanged(weather_);
    if (on_) {
        Layout();
        surface_.Invalidate();
    }
}

void MenuBar::SetWeatherLocation(const WeatherLocationOverride& location)
{
    if (location == weatherLocation_)
        return;
    weatherLocation_ = location;
    if (weatherSource_) {
        weatherSource_->SetLocation(weatherLocation_);
        weather_ = weatherSource_->Latest();
        if (on_) {
            Layout();
            surface_.Invalidate();
        }
    }
}

void MenuBar::ReloadLanguage()
{
    if (weatherSource_)
        weatherSource_->Refresh();
    if (!on_)
        return;
    clock_ = Clock();
    ScheduleClockTimer();
    Layout();
    surface_.Invalidate();
}

void CALLBACK MenuBar::ForegroundEvent(HWINEVENTHOOK, DWORD, HWND, LONG idObject, LONG, DWORD, DWORD)
{
    if (g_menuBar && idObject == OBJID_WINDOW && g_menuBar->on_) {
        g_menuBar->UpdateShown();
        g_menuBar->GuardStacking();
    }
}

void MenuBar::Place(bool reRegister)
{
    if (!on_)
        return;
    HMONITOR monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(monitor, &mi))
        return;
    const float prevScale = scale_;
    monitor_ = monitor;
    scale_ = PopupScale(mi.rcMonitor);
    rect_ = RECT{mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.top + LONG(std::lround(kHeight * scale_))};
    if (scale_ != prevScale && !apps_.empty()) {
        ++iconGen_;
        ForgetAppBitmaps();
        appIcons_.assign(apps_.size(), IconImage{});
        LoadAppIcons();
    }
    UpdateAppBar(true, reRegister);
    Layout();
    shown_ = false; // placed anew: UpdateShown shows it there
    UpdateShown();
}

void MenuBar::UpdateFullscreenStepping()
{
    if (!on_ || !monitor_) {
        steppedAside_ = revealed_ = false;
        edgeDwell_.Reset();
        leftAt_ = 0;
        KillTimer(surface_.Hwnd(), kPointerTimer);
        return;
    }
    const bool fs = FullScreenInFront(monitor_);
    if (fs != steppedAside_) {
        steppedAside_ = fs;
        if (steppedAside_) {
            SetTimer(surface_.Hwnd(), kPointerTimer, kPointerMs, nullptr);
        } else {
            KillTimer(surface_.Hwnd(), kPointerTimer);
            revealed_ = false;
            edgeDwell_.Reset();
            leftAt_ = 0;
        }
    }
    if (steppedAside_ && revealed_ && BlocksEdgeReveal(monitor_)) {
        revealed_ = false;
        leftAt_ = 0;
    }
}

void MenuBar::ShowOrRaiseSurface(HWND hwnd, bool wasVisible, bool osVisible)
{
    const CoverScan scan = ScanCoverAbove(!wasVisible || !osVisible);
    if (wasVisible && osVisible) {
        surface_.Move(rect_, true);
        if ((revealed_ || (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) && !scan.protectedAbove)
            surface_.RaiseTopmost();
        return;
    }
    if (wasVisible && !osVisible)
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    if (scan.lowestProtected)
        SetWindowPos(hwnd, scan.lowestProtected, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    if (wasVisible) {
        surface_.Move(rect_, scan.protectedAbove);
        if (!scan.protectedAbove)
            surface_.RaiseTopmost();
    } else {
        surface_.Show(rect_, false, POINT{(rect_.left + rect_.right) / 2, rect_.top}, false, !scan.protectedAbove);
    }
}

void MenuBar::UpdateShown()
{
    UpdateFullscreenStepping();
    const bool want = on_ && monitor_ && (!steppedAside_ || revealed_);
    const HWND hwnd = surface_.Hwnd();
    const bool osVisible = hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd);
    if (want == shown_ && want == surface_.Visible() && (!want || osVisible))
        return;
    shown_ = want;
    if (!want) {
        if (hwnd && GetCapture() == hwnd)
            ReleaseCapture();
        HideHoverTip();
        if (onTrayHover)
            onTrayHover(nullptr, {});
        hover_ = pressed_ = -1;
        tracking_ = false;
        surface_.Hide(false);
        Log(L"menubar: steps aside (a full-screen app)");
        return;
    }
    ShowOrRaiseSurface(hwnd, surface_.Visible(), osVisible);
    ApplyBackdrop();
    surface_.Invalidate();
}

void MenuBar::WatchPointer()
{
    if (!on_ || !monitor_ || !steppedAside_) {
        edgeDwell_.Reset();
        KillTimer(surface_.Hwnd(), kPointerTimer);
        return;
    }
    POINT p{};
    if (!GetCursorPos(&p))
        return;
    const int summonPx = EdgeSummonThicknessPx(RemoteVisible(), scale_);
    const ULONGLONG now = GetTickCount64();
    if (!revealed_) {
        MONITORINFO mi{sizeof(mi)};
        const bool inZone = GetMonitorInfoW(monitor_, &mi) && p.x >= mi.rcMonitor.left && p.x < mi.rcMonitor.right && p.y >= mi.rcMonitor.top &&
                            p.y < mi.rcMonitor.top + summonPx;
        if (!inZone) {
            edgeDwell_.Reset();
            return;
        }
        bool requireDwell = false;
        if (!AllowsMouseEdgeSummon(monitor_, &requireDwell)) {
            edgeDwell_.Reset();
            return;
        }
        const EdgeSummonVerdict verdict = requireDwell ? EdgeSummonVerdict::Dwell : EdgeSummonVerdict::Immediate;
        if (!EdgeDwellSatisfied(verdict, edgeDwell_, now))
            return;
        edgeDwell_.Reset();
        revealed_ = true;
        leftAt_ = 0;
        UpdateShown();
        return;
    }
    edgeDwell_.Reset();
    if (BlocksEdgeReveal(monitor_)) {
        revealed_ = false;
        leftAt_ = 0;
        UpdateShown();
        return;
    }
    RECT zone = rect_;
    zone.bottom += LONG(std::lround(8.f * scale_));
    if (PtInRect(&zone, p) || (keepShown && keepShown())) {
        leftAt_ = 0;
        return;
    }
    if (!leftAt_)
        leftAt_ = now;
    else if (now - leftAt_ >= kLeaveMs) {
        revealed_ = false;
        leftAt_ = 0;
        UpdateShown();
    }
}

MenuBar::CoverScan MenuBar::ScanCoverAbove(bool scanAll) const
{
    CoverScan scan;
    if (!monitor_ || GameInFront(monitor_)) {
        scan.protectedAbove = monitor_ != nullptr;
        return scan;
    }
    const DWORD selfPid = GetCurrentProcessId();
    const HWND fg = GetForegroundWindow();
    const HWND selfHwnd = surface_.Hwnd();
    for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) {
        if (!scanAll && w == selfHwnd)
            break;
        if (w == selfHwnd || !IsWindowVisible(w) || IsIconic(w))
            continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid == selfPid || IsCloakedWindow(w))
            continue;
        const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if (IsClickThroughLayered(ex))
            continue;
        wchar_t cls[96] = {};
        GetClassNameW(w, cls, 96);
        // #370-3a: Progman/WorkerW (e.g. raised during Show Desktop Win+D) never cover MenuBar as
        // protected overlays; MenuBar must raise above the desktop.
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) {
            if (!scanAll && !scan.cover)
                scan.cover = w;
            continue;
        }
        if (scanAll && !(ex & WS_EX_TOPMOST))
            continue;
        RECT r{}, overlap{};
        if (!GetWindowRect(w, &r) || !IntersectRect(&overlap, &r, &rect_))
            continue;
        const bool coversMon = CoversMonitor(w, r);
        const LONG_PTR style = GetWindowLongPtrW(w, GWL_STYLE);
        const bool allowlistedTopmost = revealed_ && (ex & WS_EX_TOPMOST) && coversMon && IsEdgeSummonAllowlistedWindow(w);
        const bool isProtected = ((ex & WS_EX_TOPMOST) && coversMon && !allowlistedTopmost) || IsGameWindow(w) || IsRemoteDesktopConnectionBarClass(cls) ||
                                 ShouldIgnoreTopmostOverlayWindow(cls, style, ex, fg && w == fg, fg && GetWindow(w, GW_OWNER) == fg, coversMon);
        if (isProtected) {
            scan.protectedAbove = true;
            scan.lowestProtected = w;
        } else if (!scan.cover) {
            scan.cover = w;
        }
    }
    return scan;
}

void MenuBar::GuardStacking()
{
    if (!on_ || !shown_ || !surface_.Visible() || !monitor_)
        return;
    const HWND hwnd = surface_.Hwnd();
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd))
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    const CoverScan scan = ScanCoverAbove(false);
    const bool lostTopmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0;
    if (!scan.protectedAbove && (scan.cover || lostTopmost)) {
        if (!scan.cover || AllowRaise(raises_, scan.cover))
            surface_.RaiseTopmost();
    }
}

// The strip at the top of the screen is the bar's: maximized windows end below it.
void MenuBar::UpdateAppBar(bool on, bool reRegister)
{
    APPBARDATA abd{sizeof(abd)};
    abd.hWnd = surface_.Hwnd();
    if (!abd.hWnd)
        return;
    UINT_PTR out = 0;
    HWND currentTray = ShellTaskbar();
    DWORD currentPid = 0;
    if (currentTray)
        GetWindowThreadProcessId(currentTray, &currentPid);
    if (!on) {
        if (appBar_ || appBarRemovePending_ || appBarEverAttempted_) {
            const bool removed = TryAppBarMessage(ABM_REMOVE, abd, out);
            if (ConfirmMenuBarAppBarRemoval(removed, out, currentTray, currentPid, appBarShellTray_, appBarShellPid_)) {
                appBar_ = false;
                appBarRemovePending_ = false;
                appBarNeedsReRegister_ = false;
                appBarEverAttempted_ = false;
                appBarRemoveRetries_ = 0;
                appBarShellTray_ = nullptr;
                appBarShellPid_ = 0;
                KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
            } else {
                ++appBarRemoveRetries_;
                if (appBar_ || appBarRemoveRetries_ < kMaxRemoveRetries) {
                    appBarRemovePending_ = true;
                    SetTimer(surface_.Hwnd(), kRemoveRetryTimer, kRemoveRetryMs, nullptr);
                } else {
                    appBarRemovePending_ = false;
                    appBarEverAttempted_ = false;
                    appBarRemoveRetries_ = 0;
                    KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
                }
            }
        } else {
            appBarNeedsReRegister_ = false;
            appBarRemoveRetries_ = 0;
            appBarShellTray_ = nullptr;
            appBarShellPid_ = 0;
            KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
        }
        return;
    }
    if (!on_)
        return;
    KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
    appBarRemovePending_ = false;
    appBarRemoveRetries_ = 0;
    const bool sameConfirmedShell =
        appBar_ && appBarShellTray_ != nullptr && currentTray == appBarShellTray_ && currentPid != 0 && currentPid == appBarShellPid_;
    if (!sameConfirmedShell || reRegister || appBarNeedsReRegister_) {
        abd.uCallbackMessage = AppBarNotice();
        appBarEverAttempted_ = true;
        if (!TryAppBarMessage(ABM_NEW, abd, out)) {
            appBarNeedsReRegister_ = true;
            return;
        }
        if (out == 0 && !sameConfirmedShell && currentTray != nullptr) {
            UINT_PTR removeOut = 0;
            TryAppBarMessage(ABM_REMOVE, abd, removeOut);
            abd.uCallbackMessage = AppBarNotice();
            out = 0;
            if (!TryAppBarMessage(ABM_NEW, abd, out)) {
                appBarNeedsReRegister_ = true;
                return;
            }
        }
        if (out != 0) {
            appBar_ = true;
            appBarNeedsReRegister_ = false;
            appBarShellTray_ = currentTray;
            appBarShellPid_ = currentPid;
        } else if (sameConfirmedShell) {
            appBarNeedsReRegister_ = false;
        } else {
            appBar_ = false;
            appBarShellTray_ = nullptr;
            appBarShellPid_ = 0;
            appBarNeedsReRegister_ = true;
            return;
        }
    }
    const LONG h = rect_.bottom - rect_.top;
    abd.uEdge = ABE_TOP;
    abd.rc = rect_;
    if (!TryAppBarMessage(ABM_QUERYPOS, abd, out)) {
        appBarNeedsReRegister_ = true;
        return;
    }
    abd.rc.bottom = abd.rc.top + h;
    if (!TryAppBarMessage(ABM_SETPOS, abd, out)) {
        appBarNeedsReRegister_ = true;
        return;
    }
    if (!EqualRect(&abd.rc, &rect_))
        Log(L"menubar: app bar granted (%ld,%ld,%ld,%ld), wanted (%ld,%ld,%ld,%ld)", abd.rc.left, abd.rc.top, abd.rc.right, abd.rc.bottom, rect_.left,
            rect_.top, rect_.right, rect_.bottom);
}

void MenuBar::ScheduleClockTimer()
{
    if (!on_ || !surface_.Hwnd())
        return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const UINT elapsedMs = UINT(st.wSecond) * 1000U + UINT(st.wMilliseconds);
    const UINT delayMs = std::clamp<UINT>(elapsedMs < 60000U ? (60000U - elapsedMs + 50U) : 60050U, 250U, 60100U);
    SetTimer(surface_.Hwnd(), kClockTimer, delayMs, nullptr);
}

bool MenuBar::HandleAppBarNotice(WPARAM w)
{
    if (w == ABN_POSCHANGED) {
        switch (DecideMenuBarPosChanged(on_, appBar_)) {
        case MenuBarPosChangedAction::RemoveAppBar:
            appBarRemovePending_ = true;
            appBarRemoveRetries_ = 0;
            UpdateAppBar(false);
            break;
        case MenuBarPosChangedAction::RePlace:
            Place();
            GuardStacking();
            break;
        case MenuBarPosChangedAction::Ignore: break;
        }
    } else if (w == ABN_FULLSCREENAPP) {
        UpdateShown();
    }
    return true;
}

bool MenuBar::HandleStateMessage(UINT m, WPARAM w, LPARAM l)
{
    if (m == kMsgWeather) {
        WeatherChanged();
        return true;
    }
    if (m == kMsgIcons) {
        std::vector<IconImage> icons;
        unsigned fetchedGen = 0;
        {
            std::lock_guard g(iconMutex_);
            fetchedGen = pendingIconGen_;
            if (fetchedGen == iconGen_ && w == iconGen_)
                icons = std::move(pendingIcons_);
            else if (fetchedGen == w)
                pendingIcons_.clear();
        }
        if (!icons.empty() && w == iconGen_ && fetchedGen == iconGen_ && icons.size() == apps_.size()) {
            appIcons_ = std::move(icons);
            ForgetAppBitmaps();
            if (on_)
                surface_.Invalidate();
        }
        return true;
    }
    if (m == kMsgRadio && (btPresent_ != (w != 0) || btOn_ != (l != 0))) {
        btPresent_ = w != 0, btOn_ = l != 0;
        if (on_) {
            Layout();
            surface_.Invalidate();
        }
    }
    return m == kMsgRadio;
}

bool MenuBar::Message(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    if (m == AppBarNotice() && AppBarNotice())
        return HandleAppBarNotice(w);
    if (m == WM_SYSCOMMAND && (w & 0xFFF0) == SC_MINIMIZE) {
        result = 0;
        return true;
    }
    // Windows' light or dark mode changed: the system style turns with it.
    if (m == WM_SETTINGCHANGE && style_ == MenuBarStyle::System && l && wcscmp(reinterpret_cast<const wchar_t*>(l), L"ImmersiveColorSet") == 0) {
        if (const bool light = SystemUsesLight(); light != systemLight_) {
            systemLight_ = light;
            if (on_)
                ApplyBackdrop(), surface_.Invalidate();
        }
        return false;
    }
    if (m == WM_TIMECHANGE) {
        if (on_) {
            clock_ = Clock();
            ScheduleClockTimer();
            Layout();
            surface_.Invalidate();
        }
        return false;
    }
    if (m == kMsgWeather || m == kMsgIcons || m == kMsgRadio)
        return HandleStateMessage(m, w, l);
    switch (m) {
    case WM_TIMER: return TimerMessage(w);
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        RefreshDisplays(); // off, it holds no room: a display change at logon must not reserve one
        result = 0;
        return true;
    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(l) != surface_.Hwnd() && pressed_ >= 0) {
            pressed_ = -1;
            surface_.Invalidate();
        }
        return true;
    case WM_MOUSEMOVE:
    case WM_MOUSELEAVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_RBUTTONUP: return MouseMessage(m, POINT{GET_X_LPARAM(l), GET_Y_LPARAM(l)});
    default: return false;
    }
}

bool MenuBar::TimerMessage(WPARAM w)
{
    if (w == kClockTimer) {
        if (!on_)
            return true;
        if (std::wstring now = Clock(); now != clock_) {
            clock_ = std::move(now);
            Layout();
            surface_.Invalidate();
        }
        ScheduleClockTimer();
        return true;
    }
    if (w == kTrayTimer) {
        if (on_ && Shows(L"tray") && refreshTray)
            refreshTray();
        return true;
    }
    if (w == kStackTimer) {
        if (!on_)
            return true;
        HWND tray = ShellTaskbar();
        DWORD pid = 0;
        if (tray)
            GetWindowThreadProcessId(tray, &pid);
        const bool shellChanged = appBar_ && tray && (tray != appBarShellTray_ || pid != appBarShellPid_);
        if (monitor_ && (appBarNeedsReRegister_ || shellChanged))
            UpdateAppBar(true, true);
        UpdateShown();
        GuardStacking();
        return true;
    }
    if (w == kPointerTimer) {
        if (on_)
            WatchPointer();
        return true;
    }
    if (w == kTipTimer) {
        KillTimer(surface_.Hwnd(), kTipTimer);
        ShowHoverTip();
        return true;
    }
    if (w == kRemoveRetryTimer) {
        if (!on_ && (appBar_ || appBarRemovePending_))
            UpdateAppBar(false);
        else
            KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
        return true;
    }
    return false;
}

bool MenuBar::MouseMessage(UINT m, POINT pt)
{
    switch (m) {
    case WM_MOUSEMOVE: {
        if (!tracking_) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, surface_.Hwnd(), 0};
            tracking_ = TrackMouseEvent(&tme) != FALSE;
        }
        if (const int i = ItemAt(pt); i != hover_) {
            hover_ = i;
            surface_.Invalidate();
            ArmHoverTip();
            if (onTrayHover) {
                if (i >= 0 && items_[size_t(i)].key.starts_with(L"#app:")) {
                    const size_t slot = std::stoul(items_[size_t(i)].key.substr(5));
                    if (const auto tray = TrayForSlot(slot))
                        onTrayHover(tray.get(), EntryRect(items_[size_t(i)].key));
                    else
                        onTrayHover(nullptr, {});
                } else {
                    onTrayHover(nullptr, {});
                }
            }
        }
        return true;
    }
    case WM_MOUSELEAVE:
        tracking_ = false;
        HideHoverTip();
        if (onTrayHover)
            onTrayHover(nullptr, {});
        if (pressed_ >= 0 || hover_ >= 0)
            pressed_ = hover_ = -1, surface_.Invalidate();
        return true;
    case WM_LBUTTONDOWN: {
        HideHoverTip();
        const int i = ItemAt(pt);
        if (i >= 0) {
            pressed_ = i;
            SetCapture(surface_.Hwnd());
            surface_.Invalidate();
        }
        return true;
    }
    case WM_LBUTTONUP: {
        const int i = ItemAt(pt);
        const bool same = i >= 0 && i == pressed_;
        pressed_ = -1;
        if (GetCapture() == surface_.Hwnd())
            ReleaseCapture();
        surface_.Invalidate();
        if (same)
            Press(i);
        return true;
    }
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN: HideHoverTip(); return true;
    case WM_MBUTTONUP:
    case WM_RBUTTONUP: {
        const int i = ItemAt(pt);
        if (i >= 0 && items_[size_t(i)].key.starts_with(L"#app:")) {
            const auto& key = items_[size_t(i)].key;
            if (const auto tray = TrayForSlot(std::stoul(key.substr(5)))) {
                if (m == WM_MBUTTONUP && onTrayMiddleClick)
                    onTrayMiddleClick(*tray, EntryRect(key));
                if (m == WM_RBUTTONUP && onTrayClick)
                    onTrayClick(*tray, EntryRect(key), true);
            }
        }
        return true;
    }
    default: return false;
    }
}

// A right-hand entry: its panel opens below it.
void MenuBar::Press(int index)
{
    if (index < 0 || size_t(index) >= items_.size())
        return;
    const std::wstring key = items_[size_t(index)].key;
    const RECT anchor = EntryRect(key);
    if (key.starts_with(L"#app:")) { // its tray icon's click when it has one, as in the tray; else the app
        const size_t slot = std::stoul(key.substr(5));
        if (const auto tray = TrayForSlot(slot); tray && onTrayClick) {
            onTrayClick(*tray, anchor, false);
            return;
        }
        const size_t appIdx = slot < appSlots_.size() ? appSlots_[slot].appIndex : slot;
        if (appIdx < apps_.size() && onApp)
            onApp(apps_[appIdx]);
    } else if (key == L"#atrium" && onAtrium)
        onAtrium();
    else if (key == L"#settings" && onSettings)
        onSettings();
    else if (key == L"#files" && onFiles)
        onFiles();
    else if (key == L"#clock" && onClock)
        onClock(anchor, rect_);
    else if (key == L"#network" && onWifi)
        onWifi(anchor, rect_);
    else if (key == L"#bluetooth" && onBluetooth)
        onBluetooth(anchor, rect_);
    else if (key == L"#control" && onControl)
        onControl(anchor, rect_);
    else if (key == L"#tray" && onTray)
        onTray(anchor, rect_);
    else if (key == L"#nowplaying" && onNowPlaying)
        onNowPlaying(anchor, rect_);
    else if (key == L"#spotlight" && onSpotlight)
        onSpotlight();
    else if (key == L"#weather" && onWeather)
        onWeather(anchor, rect_);
    else if (key == L"#ime" && onIme)
        onIme();
}

} // namespace atrium
