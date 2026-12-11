#include "app_runtime.h"

#include "app_launch.h"
#include "extras_host.h"
#include "localization.h"
#include "settings_server.h"
#include "shell/app_catalog.h"
#include "shell/shell_launch.h"
#include "shell/task_model.h"
#include "shell/tray_model.h"
#include "ui/calendar_panel.h"
#include "ui/control_center.h"
#include "ui/glass_menu.h"
#include "ui/menu_bar.h"
#include "ui/notifications.h"
#include "ui/tray_panel.h"
#include "utf8_util.h"
#include "win32_path.h"

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>

namespace atrium {

namespace {

// A click on an entry while its panel is open closes it; the press that closed it must not open it again.
template<class Panel, class OpenFn> void TogglePanel(Panel& panel, OpenFn open)
{
    if (panel.Visible()) {
        panel.Close();
        return;
    }
    if (GetTickCount64() - panel.LastClosed() < 400)
        return;
    open();
    g_app.notes->PanelsChanged();
}

// What Stage Manager's list keeps for an app (stage_excluded.h): its program's file name, else its
// package's prefix (the AUMID's family, up to its '_'), else its AUMID.
std::wstring StageEntryFor(const CatalogApp& app)
{
    if (const std::wstring target = LowerAppKey(app.target); target.ends_with(L".exe"))
        return target.substr(target.find_last_of(L"\\/") + 1);
    std::wstring aumid = LowerAppKey(app.aumid);
    if (const size_t under = aumid.find(L'_'); under != std::wstring::npos && aumid.find(L'!') != std::wstring::npos)
        return aumid.substr(0, under + 1);
    return aumid;
}

std::wstring FileNameFolded(std::wstring_view path)
{
    const size_t slash = path.find_last_of(L"\\/");
    return FoldCase(std::wstring(slash == std::wstring_view::npos ? path : path.substr(slash + 1)));
}

bool SameInstallFolderMatch(std::wstring_view x, std::wstring_view y)
{
    if (x.empty() || y.empty() || FoldCase(std::wstring(x)) != FoldCase(std::wstring(y)))
        return false;
    const std::wstring leaf = FileNameFolded(x);
    if (leaf.empty() || leaf == L"program files" || leaf == L"program files (x86)" || leaf == L"windows" || leaf == L"users" || leaf == L"local" ||
        leaf == L"roaming")
        return false;
    return x.find_first_of(L"\\/") != std::wstring_view::npos;
}

bool SameInstallTreeExe(std::wstring_view a, std::wstring_view b)
{
    if (a.find_first_of(L"\\/") == std::wstring_view::npos || b.find_first_of(L"\\/") == std::wstring_view::npos)
        return false;
    const std::wstring nameA = FileNameFolded(a), nameB = FileNameFolded(b);
    if (nameA.empty() || nameA != nameB)
        return false;
    auto parentDir = [](std::wstring_view p) {
        const size_t s = p.find_last_of(L"\\/");
        return s == std::wstring_view::npos ? std::wstring_view{} : p.substr(0, s);
    };
    const std::wstring_view dirA = parentDir(a), dirB = parentDir(b);
    const std::wstring_view gpA = parentDir(dirA), gpB = parentDir(dirB);
    return SameInstallFolderMatch(dirA, gpB) || SameInstallFolderMatch(gpA, dirB) || SameInstallFolderMatch(gpA, gpB);
}

bool KeptAppExeMatches(const TrayIcon& icon, const std::wstring& exe)
{
    if (exe.empty())
        return false;
    if (tray_detail::IconMatchesTrustedExe(icon, exe))
        return true;
    return icon.trustedIdentity && !icon.exe.empty() && SameInstallTreeExe(icon.exe, exe);
}

// A kept app of the menu bar: to its windows as the bar's icon would (TaskModel's key for it), else started.
void OpenKeptApp(const PinnedApp& app)
{
    const std::wstring key = detail::ResolveTaskPin(app).key;
    const std::wstring_view baseKey = StripTaskKeyPid(key);
    for (const TaskItem& t : g_app.tasks->Snapshot())
        if ((t.key == key || StripTaskKeyPid(t.key) == baseKey) && !t.windows.empty()) {
            g_app.tasks->Activate(t.key);
            return;
        }
    LaunchRequest req;
    if (!app.path.empty()) {
        req.target = app.path;
        req.parameters = app.args;
        req.kind = LowerAppKey(app.path).ends_with(L".lnk") ? LaunchTargetKind::Shortcut : LaunchTargetKind::Executable;
    } else {
        req.target = app.aumid;
        req.kind = LaunchTargetKind::AppUserModelId;
    }
    req.preferExplorerShell = !req.target.empty() && (req.kind != LaunchTargetKind::AppUserModelId || req.parameters.empty());
    ShellLaunchAsync(std::move(req));
}

// A kept app as the tray knows its icons: its program, else its package's family (the AUMID's part before '!').
std::pair<std::wstring, std::wstring> KeptAppIdentity(const PinnedApp& app)
{
    std::wstring family = FoldCase(app.aumid.substr(0, app.aumid.find(L'!')));
    if (family.find(L'_') == std::wstring::npos)
        family.clear(); // not a package's
    return {FoldCase(detail::ResolveTaskPin(app).exe), std::move(family)};
}

} // namespace

void ToggleIme()
{
    if (g_app.imeWatcher)
        g_app.imeWatcher->Toggle();
}

void PickAppsForSettings(uint64_t id, PickPurpose purpose)
{
    namespace json = winrt::Windows::Data::Json;
    const wchar_t* title = purpose == PickPurpose::Stage ? Tr(L"Choose apps Stage Manager leaves alone") :
                           purpose == PickPurpose::Dock  ? Tr(L"Choose apps for the taskbar") :
                                                           Tr(L"Choose apps for the menu bar");
    g_app.extras->PickApps(title, {}, [id](const std::optional<std::vector<CatalogApp>>& picked) {
        json::JsonObject r;
        r.SetNamedValue(L"op", json::JsonValue::CreateStringValue(picked ? L"ok" : L"cancelled"));
        json::JsonArray apps;
        for (const CatalogApp& app : picked.value_or(std::vector<CatalogApp>{})) {
            const PinnedApp pin = AppCatalog::PinFor(app);
            json::JsonObject a;
            a.SetNamedValue(L"name", json::JsonValue::CreateStringValue(pin.name));
            a.SetNamedValue(L"path", json::JsonValue::CreateStringValue(pin.path));
            a.SetNamedValue(L"args", json::JsonValue::CreateStringValue(pin.args));
            a.SetNamedValue(L"aumid", json::JsonValue::CreateStringValue(pin.aumid));
            a.SetNamedValue(L"exe", json::JsonValue::CreateStringValue(app.target));
            a.SetNamedValue(L"stageEntry", json::JsonValue::CreateStringValue(StageEntryFor(app)));
            apps.Append(a);
        }
        r.SetNamedValue(L"apps", apps);
        if (g_app.server)
            g_app.server->FinishPick(id, WideToUtf8(std::wstring(r.Stringify())));
    });
}

// The menu bar (ui/menu_bar.h) wired to the host: Atrium opens the settings, and the entries open the
// same panels as the bar's, below it.
void InitializeMenuBar(HINSTANCE instance)
{
    g_app.menuBar = std::make_unique<MenuBar>(instance);
    MenuBar& bar = *g_app.menuBar;
    auto control = [](ControlCenter::Panel panel) {
        return [panel](RECT anchor, RECT strip) { TogglePanel(*g_app.control, [&] { g_app.control->Open(anchor, strip, panel); }); };
    };
    bar.onControl = control(ControlCenter::Panel::All);
    bar.onWifi = control(ControlCenter::Panel::Wifi);
    bar.onBluetooth = control(ControlCenter::Panel::Bluetooth);
    bar.onClock = [](RECT anchor, RECT strip) { TogglePanel(*g_app.calendar, [&] { g_app.calendar->Open(anchor, strip); }); };
    // The bar's tray and now-playing entries: the same panel and card, below the menu bar.
    bar.onTray = [](RECT anchor, RECT strip) {
        if (g_app.trayPanel)
            TogglePanel(*g_app.trayPanel, [&] { g_app.trayPanel->Open(anchor, strip, GetForegroundWindow()); });
    };
    bar.onNowPlaying = [](RECT anchor, RECT strip) {
        if (g_app.extras)
            g_app.extras->ToggleNowPlaying(anchor, strip);
    };
    if (g_app.extras)
        g_app.extras->SetMenuMusic(
            [](const std::shared_ptr<MusicFeed>& feed, bool shown, const std::wstring& tip) {
                if (g_app.menuBar)
                    g_app.menuBar->SetMusic(feed, shown, tip);
            },
            [] {
                if (g_app.menuBar)
                    g_app.menuBar->WakeMusic();
            });
    bar.onAtrium = [] { OpenSettings(); }; // as macOS's apple menu opens the system's settings
    bar.onApp = OpenKeptApp;
    bar.appIdentity = KeptAppIdentity;
    bar.traySnapshot = [] { return g_app.tray ? g_app.tray->Icons() : std::vector<TrayIcon>{}; };
    bar.matchesPinnedApp = [](const TrayIcon& icon, const std::wstring& exe, const std::wstring& family) {
        return KeptAppExeMatches(icon, exe) || (!family.empty() && icon.packageFamily == family);
    };
    bar.refreshTray = [] {
        if (g_app.tray)
            g_app.tray->Refresh();
    };
    bar.onTrayMiddleClick = [](const TrayIcon& icon, RECT cell) {
        if (g_app.tray)
            g_app.tray->MiddleClick(icon, cell);
    };
    bar.trayAttention = [](const TrayIcon& icon) { return g_app.trayPanel && g_app.trayPanel->HasAttention(icon); };
    bar.onTrayClick = [](const TrayIcon& icon, RECT cell, bool right) {
        if (g_app.trayPanel)
            g_app.trayPanel->ActivateIcon(icon, cell, right);
    };
    bar.onTrayHover = [&bar](const TrayIcon* icon, RECT cell) {
        if (g_app.trayPanel)
            g_app.trayPanel->MenuBarHover(icon, cell, bar.BarWindow());
    };
    bar.onSettings = [] { // Windows' Settings
        LaunchRequest req;
        req.target = L"ms-settings:";
        req.kind = LaunchTargetKind::Uri;
        ShellLaunchAsync(std::move(req));
    };
    // The weather's own page (the centre's glass), which opens Windows' Weather (MSN Weather) at its foot.
    bar.onWeather = [](RECT anchor, RECT strip) {
        g_app.control->SetWeather(g_app.menuBar->CurrentWeather());
        TogglePanel(*g_app.control, [&] { g_app.control->Open(anchor, strip, ControlCenter::Panel::Weather); });
    };
    bar.onWeatherChanged = [](const Weather& weather) { g_app.control->SetWeather(weather); };
    bar.onSpotlight = [] {
        if (g_app.extras)
            g_app.extras->ToggleSpotlight();
    };
    bar.onFiles = [] { // File Explorer, a new window
        LaunchRequest req;
        req.target = L"explorer.exe";
        req.kind = LaunchTargetKind::Executable;
        ShellLaunchAsync(std::move(req));
    };
    bar.onIme = ToggleIme;
    bar.keepShown = [] {
        return g_app.control->Visible() || g_app.calendar->Visible() ||
               (g_app.trayPanel && (g_app.trayPanel->Visible() || g_app.trayPanel->MenuSessionActive())) || g_app.menu->Visible() ||
               (g_app.extras && g_app.extras->AnyPopupVisible());
    };
    bar.SetStatus(g_app.lastStatus);
}

} // namespace atrium
