// The menu bar at the top of the main display, after macOS's: Atrium at the left, where macOS has its
// Apple menu (a click opens Atrium's settings), and on the right the entries chosen in menuBarItems
// (the tray, input method, weather, Bluetooth, battery, network, the control centre, now playing, the
// clock: the bar's own entries in the bar's order, opening the same panels below it), with the
// apps kept on it (menuBarApps) to their left: an app with a tray icon shows that icon as the tray
// panel does (its live picture, the red dot while it waits for attention, its clicks and its menu),
// others their app's icon. An app bar:
// it keeps its strip of the screen, so maximized windows end below it; a full-screen app in front
// has the screen and the bar goes meanwhile. Three looks (menuBarStyle): light and dark (the
// system's acrylic blur of what is behind, tinted), transparent (no backdrop; the ink follows what is
// behind it region by region, as the bar's popups do: an invisible piece of the bar's glass measures it).
// Everything is drawn in the one ink of the look, as macOS draws its menu bar.
#pragma once

#include "icon_image.h"
#include "pinned_app.h"
#include "render/music_bars.h"
#include "shell/displays.h"
#include "shell/weather.h"
#include "status.h"
#include "ui/surface.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace atrium {

struct TrayIcon;

// System: light or dark as Windows' own taskbar is (SystemUsesLightTheme), following it as it changes.
enum class MenuBarStyle { Light, Dark, Transparent, System };

constexpr MenuBarStyle ParseMenuBarStyle(std::wstring_view name)
{
    return name == L"dark"        ? MenuBarStyle::Dark :
           name == L"transparent" ? MenuBarStyle::Transparent :
           name == L"system"      ? MenuBarStyle::System :
                                    MenuBarStyle::Light;
}

// #370-4: MenuBar IME item visibility is governed by menuBar && "ime" in menuBarItems,
// independent of the Dock's imeStatus switch.
inline bool MenuBarShowsIme(bool menuBarOn, const std::vector<std::wstring>& items) { return menuBarOn && std::ranges::find(items, L"ime") != items.end(); }

inline bool ShouldEnableImeWatcher(bool barOn, bool imeStatus, bool menuBarOn, const std::vector<std::wstring>& menuBarItems)
{
    return (barOn && imeStatus) || MenuBarShowsIme(menuBarOn, menuBarItems);
}

enum class MenuBarPosChangedAction { Ignore, RemoveAppBar, RePlace };

// #373-3 / #384: a disabled MenuBar never places or reserves workarea on ABN_POSCHANGED;
// even if local appBar_ desynced, Explorer sending ABN_POSCHANGED means it still holds surface_.Hwnd().
inline MenuBarPosChangedAction DecideMenuBarPosChanged(bool on, bool appBarRegistered)
{
    (void)appBarRegistered;
    return on ? MenuBarPosChangedAction::RePlace : MenuBarPosChangedAction::RemoveAppBar;
}

inline bool ConfirmMenuBarAppBarRemoval(bool delivered, UINT_PTR out, HWND currentTray, DWORD currentPid, HWND regTray, DWORD regPid)
{
    if (delivered && out != 0)
        return true;
    return currentTray != nullptr && currentPid != 0 && ((regTray != nullptr && currentTray != regTray) || (regPid != 0 && currentPid != regPid));
}

class MenuBar {
public:
    explicit MenuBar(HINSTANCE instance);
    ~MenuBar();
    MenuBar(const MenuBar&) = delete;
    MenuBar& operator=(const MenuBar&) = delete;

    // On or off, its look, its entries (kMenuBarItems ids) and the apps kept on it. UI thread.
    void Apply(bool on, MenuBarStyle style, const std::vector<std::wstring>& items, const std::vector<PinnedApp>& apps);
    bool On() const { return on_; }
    // Displays, scaling or the work area changed: placed again.
    void RefreshDisplays();
    void OnTaskbarCreated();
    void SetStatus(const SystemStatus& status);
    void SetIme(const std::wstring& glyph);
    void SetWeatherLocation(const WeatherLocationOverride& location);
    // Now playing (ExtrasHost): whether a player's session shows the entry, its level, and the track.
    void SetMusic(std::shared_ptr<MusicFeed> feed, bool shown, std::wstring tip);
    void WakeMusic(); // the music started again: its bars move
    void ReloadLanguage();
    // The bar's glass on screen (popups open below it), and an entry's ("#control", "#clock").
    RECT BarRect() const { return rect_; }
    HWND BarWindow() const { return surface_.Hwnd(); }
    RECT EntryRect(const std::wstring& key) const;

    // The control centre, or its Wi-Fi, Bluetooth or weather page alone (the network, Bluetooth and weather entries).
    std::function<void(RECT anchor, RECT bar)> onControl, onWifi, onBluetooth, onWeather, onClock, onTray, onNowPlaying;
    std::function<void()> onIme, onAtrium, onSettings, onFiles, onSpotlight;
    // The weather the entry shows, and when it changes (the weather page follows it).
    const Weather& CurrentWeather() const { return weather_; }
    std::function<void(const Weather& weather)> onWeatherChanged;
    std::function<void(const PinnedApp& app)> onApp; // a kept app: to its window, or started
    // A kept app's program (lower case; empty for a packaged app) and package family (lower case).
    std::function<std::pair<std::wstring, std::wstring>(const PinnedApp& app)> appIdentity;
    std::function<std::vector<TrayIcon>()> traySnapshot;
    std::function<bool(const TrayIcon&, const std::wstring& exe, const std::wstring& family)> matchesPinnedApp;
    std::function<void()> refreshTray;
    std::function<void(const TrayIcon&, RECT cell)> onTrayMiddleClick;
    std::function<bool(const TrayIcon& icon)> trayAttention;
    std::function<void(const TrayIcon& icon, RECT cell, bool right)> onTrayClick;
    std::function<void(const TrayIcon* icon, RECT cell)> onTrayHover;
    // The tray's icons or the apps' attention changed: the kept apps are drawn again.
    void TrayChanged();
    // True while a popup opened from the menu bar is open: a revealed menu bar stays up.
    std::function<bool()> keepShown;

private:
    friend struct MenuBarTestAccess;
    struct Item {
        std::wstring key; // left: "#atrium", "#settings", "#files"; right: "#ime", "#weather", "#bluetooth", ...
        float left = 0, right = 0; // DIP
    };
    struct AppSlot {
        size_t appIndex = 0;
        std::shared_ptr<const TrayIcon> tray;
    };
    struct SlotBitmapCache {
        uint64_t trayVersion = 0;
        bool hadTray = false;
    };

    static constexpr UINT kMsgWeather = WM_APP + 1;
    static constexpr UINT kMsgIcons = WM_APP + 2;
    static constexpr UINT kMsgRadio = WM_APP + 3;
    static constexpr float kHeight = 24, kTextPx = 13, kTitlePad = 9, kEdge = 10, kSlotW = 30, kPlateInset = 2.5f, kPlateR = 5;
    static constexpr float kGlyphPx = 14, kFanR = 10, kBatteryW = 24, kPercentPx = 12, kAppPx = 14;
    static constexpr float kTipFontPx = 12, kTipPadX = 10, kTipPadY = 5, kTipMinH = 24, kTipRadius = 7;

    static void CALLBACK ForegroundEvent(HWINEVENTHOOK, DWORD, HWND, LONG idObject, LONG, DWORD, DWORD);
    bool Message(UINT m, WPARAM w, LPARAM l, LRESULT& result);
    bool HandleAppBarNotice(WPARAM w);
    bool HandleStateMessage(UINT m, WPARAM w, LPARAM l);
    bool MouseMessage(UINT m, POINT pt);
    bool TimerMessage(WPARAM w);
    void ScheduleClockTimer();
    void Paint(Canvas& c);
    void PaintEntry(Canvas& c, const Item& it, D2D1_COLOR_F ink);
    void Layout();
    void Place(bool reRegister = false);
    void UpdateShown();
    void UpdateFullscreenStepping();
    void ShowOrRaiseSurface(HWND hwnd, bool wasVisible, bool osVisible);
    void WatchPointer();
    struct CoverScan {
        HWND cover = nullptr;
        HWND lowestProtected = nullptr;
        bool protectedAbove = false;
    };
    CoverScan ScanCoverAbove(bool scanAll = false) const;
    void GuardStacking();
    void UnhookEvents();
    void UpdateAppBar(bool on, bool reRegister = false);
    void ApplyBackdrop();
    void UpdateSources(); // the weather and the radios are read while their entries show
    void WeatherChanged(); // a new reading from the weather source
    void StopRadios();
    void LoadAppIcons(); // the kept apps' icons, read on a worker
    void RunIconWorker();
    void StopIconThread();
    void ForgetAppBitmaps();
    void PruneSlotBitmaps();
    int ItemAt(POINT px) const;
    bool SyncAppSlots();
    std::shared_ptr<const TrayIcon> TrayForSlot(size_t slot) const;
    void PaintApp(Canvas& c, size_t slot, float cx, float mid);
    void ArmHoverTip();
    void ShowHoverTip();
    void HideHoverTip();
    void UpdateHoverTip();
    std::wstring HoverTipTextFor(size_t itemIndex) const;
    void Press(int index);
    std::wstring Clock() const;
    float TextWidth(const std::wstring& s, bool bold) const; // DIP
    bool Shows(const wchar_t* id) const;

    Surface surface_;
    bool on_ = false;
    bool shown_ = false; // on screen (not stepped aside for a full-screen app)
    bool steppedAside_ = false;
    bool revealed_ = false;
    EdgeDwellState edgeDwell_;
    ULONGLONG leftAt_ = 0;
    std::map<HWND, std::pair<int, ULONGLONG>> raises_;
    MenuBarStyle style_ = MenuBarStyle::Light; // as chosen
    bool systemLight_ = true;                  // Windows' theme, for MenuBarStyle::System
    MenuBarStyle Look() const { return style_ != MenuBarStyle::System ? style_ : systemLight_ ? MenuBarStyle::Light : MenuBarStyle::Dark; }
    std::vector<std::wstring> shownItems_;
    static constexpr int kMaxRemoveRetries = 10;
    bool appBar_ = false;
    bool appBarNeedsReRegister_ = false;
    bool appBarRemovePending_ = false;
    bool appBarEverAttempted_ = false;
    int appBarRemoveRetries_ = 0;
    HWND appBarShellTray_ = nullptr;
    DWORD appBarShellPid_ = 0;
    RECT rect_{};    // screen px
    HMONITOR monitor_ = nullptr;
    float scale_ = 1;
    std::vector<Item> items_;
    int pressed_ = -1; // the entry held down
    int hover_ = -1;   // the entry under the pointer (a grey plate answers it)
    bool tracking_ = false;
    SystemStatus status_;
    std::wstring ime_;
    std::shared_ptr<MusicFeed> musicFeed_;
    bool musicShown_ = false;
    std::wstring musicTip_;
    MusicBars musicBars_;
    double musicMs_ = 0; // the bars' last step (ClockMs)
    std::wstring clock_;
    HWINEVENTHOOK hooks_[2]{};
    winrt::com_ptr<IDWriteFactory> dwrite_; // measuring the titles
    std::unique_ptr<WeatherSource> weatherSource_;
    Weather weather_;
    WeatherLocationOverride weatherLocation_;
    // Bluetooth: read on a worker every little while (the radio APIs block).
    std::thread radioThread_;
    HANDLE radioQuit_ = nullptr;
    bool btPresent_ = false, btOn_ = false;
    std::vector<PinnedApp> apps_;
    std::vector<std::pair<std::wstring, std::wstring>> appIds_; // appIdentity of each
    std::vector<IconImage> appIcons_; // by apps_, once read (empty meanwhile)
    std::vector<AppSlot> appSlots_;   // expanded slots (N instances -> N slots)
    std::vector<SlotBitmapCache> slotBitmapCache_;
    size_t cachedAppBitmapCount_ = 0;
    struct IconRequest {
        unsigned gen = 0;
        HWND hwnd = nullptr;
        int px = 16;
        std::vector<std::wstring> names;
    };
    unsigned iconGen_ = 0; // a new list of apps: icons read anew
    std::atomic<unsigned> iconTargetGen_{0};
    std::mutex iconMutex_;
    std::condition_variable iconCv_;
    bool iconShutdown_ = false;
    std::optional<IconRequest> iconReq_;
    unsigned pendingIconGen_ = 0;
    std::vector<IconImage> pendingIcons_;
    std::thread iconThread_;
    std::unique_ptr<Surface> tooltip_;
    std::wstring hoverTipText_;
    D2D1_SIZE_F hoverTipSize_{};
    int hoverTipItem_ = -1;
};

} // namespace atrium
