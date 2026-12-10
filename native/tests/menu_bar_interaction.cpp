#include "ui/menu_bar.h"

#include "shell/tray_model.h"

#include <gtest/gtest.h>

#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace atrium {

struct MenuBarTestAccess {
    static void ConfigureHiddenLayout(MenuBar& bar, const std::vector<std::wstring>& items, const std::wstring& ime = L"")
    {
        bar.on_ = true;
        bar.scale_ = 1.0f;
        bar.rect_ = RECT{-4000, -4000, -2720, -3976};
        bar.shownItems_ = items;
        bar.ime_ = ime;
        bar.clock_ = L"12:00";
        bar.surface_.Move(bar.rect_, true);
        bar.Layout();
    }

    static HWND Hwnd(const MenuBar& bar) { return bar.surface_.Hwnd(); }
    static int Pressed(const MenuBar& bar) { return bar.pressed_; }

    static POINT ItemCenterScreen(const MenuBar& bar, const std::wstring& key)
    {
        for (const MenuBar::Item& it : bar.items_) {
            if (it.key == key) {
                const float cxDip = (it.left + it.right) * 0.5f;
                const float cyDip = 12.0f;
                return POINT{bar.rect_.left + static_cast<LONG>(std::lround(cxDip * bar.scale_)),
                             bar.rect_.top + static_cast<LONG>(std::lround(cyDip * bar.scale_))};
            }
        }
        return POINT{bar.rect_.left - 10, bar.rect_.top - 10};
    }

    static LPARAM ScreenToClientLParam(const MenuBar& bar, POINT screenPt)
    {
        const LONG x = screenPt.x - bar.rect_.left;
        const LONG y = screenPt.y - bar.rect_.top;
        return MAKELPARAM(x, y);
    }

    static void SetImeAndRelayout(MenuBar& bar, const std::wstring& ime)
    {
        bar.ime_ = ime;
        bar.Layout();
    }

    static void SetShownItemsAndRelayout(MenuBar& bar, const std::vector<std::wstring>& items)
    {
        bar.shownItems_ = items;
        bar.Layout();
    }
};

namespace {

struct CaptureStealerWindow {
    HWND hwnd = nullptr;
    ATOM atom = 0;
    HINSTANCE instance = GetModuleHandleW(nullptr);

    CaptureStealerWindow()
    {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = instance;
        wc.lpszClassName = L"AtriumCaptureStealerTest";
        atom = RegisterClassExW(&wc);
        hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
    }

    ~CaptureStealerWindow()
    {
        if (hwnd)
            DestroyWindow(hwnd);
        if (atom)
            UnregisterClassW(reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(atom)), instance);
    }

    CaptureStealerWindow(const CaptureStealerWindow&) = delete;
    CaptureStealerWindow& operator=(const CaptureStealerWindow&) = delete;
};

} // namespace

TEST(MenuBarInteractionTest, UnpinnedTrayIconsTrackChangesAndShareTheAvailableWidth)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    MenuBarTestAccess::ConfigureHiddenLayout(bar, {L"atrium", L"clock"});
    std::vector<TrayIcon> icons(60);
    for (size_t i = 0; i < icons.size(); ++i) {
        icons[i].recordId = std::to_wstring(i);
        icons[i].shell = {1, 1, 1};
    }
    bar.traySnapshot = [&] { return icons; };
    bar.TrayChanged();
    const RECT first = bar.EntryRect(L"#app:0");
    EXPECT_GE(first.left, bar.EntryRect(L"#atrium").right);
    EXPECT_LE(first.right, bar.EntryRect(L"#tray").left);
    EXPECT_FALSE(IsRectEmpty(&first));
    EXPECT_EQ(bar.EntryRect(L"#app:59").right, 0);

    const auto cell = MenuBarTestAccess::ItemCenterScreen(bar, L"#app:0");
    const auto point = MenuBarTestAccess::ScreenToClientLParam(bar, cell);
    const HWND hwnd = MenuBarTestAccess::Hwnd(bar);
    int clicks = 0;
    bar.onTrayClick = [&](const TrayIcon& icon, RECT, bool right) {
        ++clicks;
        EXPECT_TRUE(right);
        EXPECT_EQ(icon.recordId, L"1");
    };
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, point);
    icons.erase(icons.begin());
    bar.TrayChanged();
    SendMessageW(hwnd, WM_LBUTTONUP, 0, point);
    EXPECT_EQ(clicks, 0);
    SendMessageW(hwnd, WM_RBUTTONUP, 0, point);
    EXPECT_EQ(clicks, 1);

    icons.resize(1);
    bar.TrayChanged();
    EXPECT_NE(bar.EntryRect(L"#app:0").right, 0);
    EXPECT_EQ(bar.EntryRect(L"#tray").right, 0);
    icons.clear();
    bar.TrayChanged();
    EXPECT_EQ(bar.EntryRect(L"#app:0").right, 0);
}

TEST(MenuBarInteractionTest, LeftClickSurvivesReleaseCaptureSynchronously)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    ASSERT_NE(MenuBarTestAccess::Hwnd(bar), nullptr);
    MenuBarTestAccess::ConfigureHiddenLayout(bar, {L"settings", L"clock"});

    int clockClicks = 0;
    bar.onClock = [&](RECT, RECT) { ++clockClicks; };

    const POINT clockPt = MenuBarTestAccess::ItemCenterScreen(bar, L"#clock");
    const LPARAM lp = MenuBarTestAccess::ScreenToClientLParam(bar, clockPt);
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, lp);
    EXPECT_EQ(GetCapture(), MenuBarTestAccess::Hwnd(bar));
    EXPECT_GE(MenuBarTestAccess::Pressed(bar), 0);

    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, lp);
    EXPECT_EQ(clockClicks, 1);
    EXPECT_EQ(GetCapture(), nullptr);
    EXPECT_EQ(MenuBarTestAccess::Pressed(bar), -1);
}

TEST(MenuBarInteractionTest, ExternalCaptureLossCancelsPendingClick)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    ASSERT_NE(MenuBarTestAccess::Hwnd(bar), nullptr);
    MenuBarTestAccess::ConfigureHiddenLayout(bar, {L"settings", L"clock"});

    int clockClicks = 0;
    bar.onClock = [&](RECT, RECT) { ++clockClicks; };

    const POINT clockPt = MenuBarTestAccess::ItemCenterScreen(bar, L"#clock");
    const LPARAM lp = MenuBarTestAccess::ScreenToClientLParam(bar, clockPt);
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, lp);
    ASSERT_EQ(GetCapture(), MenuBarTestAccess::Hwnd(bar));

    CaptureStealerWindow stealer;
    ASSERT_NE(stealer.hwnd, nullptr);
    SetCapture(stealer.hwnd);
    EXPECT_EQ(MenuBarTestAccess::Pressed(bar), -1);

    ReleaseCapture();
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, lp);
    EXPECT_EQ(clockClicks, 0);
}

TEST(MenuBarInteractionTest, RelayoutDuringCaptureRevalidatesShiftedAndRemovedItems)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    ASSERT_NE(MenuBarTestAccess::Hwnd(bar), nullptr);
    MenuBarTestAccess::ConfigureHiddenLayout(bar, {L"ime", L"clock"}, L"EN");

    int imeClicks = 0;
    bar.onIme = [&] { ++imeClicks; };

    const int beforePressed = MenuBarTestAccess::Pressed(bar);
    EXPECT_EQ(beforePressed, -1);
    const POINT oldImePt = MenuBarTestAccess::ItemCenterScreen(bar, L"#ime");
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, MenuBarTestAccess::ScreenToClientLParam(bar, oldImePt));
    const int pressedBeforeShift = MenuBarTestAccess::Pressed(bar);
    ASSERT_GE(pressedBeforeShift, 0);

    // Insert a left-side item ("settings") and a right-side item ("control") so #ime changes both index and x-coordinate mid-press.
    MenuBarTestAccess::SetShownItemsAndRelayout(bar, {L"settings", L"control", L"ime", L"clock"});
    const int pressedAfterShift = MenuBarTestAccess::Pressed(bar);
    const POINT newImePt = MenuBarTestAccess::ItemCenterScreen(bar, L"#ime");
    EXPECT_NE(pressedAfterShift, pressedBeforeShift);
    EXPECT_NE(newImePt.x, oldImePt.x);

    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, MenuBarTestAccess::ScreenToClientLParam(bar, newImePt));
    EXPECT_EQ(imeClicks, 1);

    // Press #ime, then remove #ime during capture before releasing.
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, MenuBarTestAccess::ScreenToClientLParam(bar, newImePt));
    EXPECT_GE(MenuBarTestAccess::Pressed(bar), 0);
    MenuBarTestAccess::SetImeAndRelayout(bar, L"");
    EXPECT_EQ(MenuBarTestAccess::Pressed(bar), -1);
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, MenuBarTestAccess::ScreenToClientLParam(bar, newImePt));
    EXPECT_EQ(imeClicks, 1);
}

TEST(MenuBarInteractionTest, DestructorReleasesActiveCapture)
{
    HWND hwnd = nullptr;
    {
        MenuBar bar(GetModuleHandleW(nullptr));
        hwnd = MenuBarTestAccess::Hwnd(bar);
        ASSERT_NE(hwnd, nullptr);
        MenuBarTestAccess::ConfigureHiddenLayout(bar, {L"clock"});
        const POINT clockPt = MenuBarTestAccess::ItemCenterScreen(bar, L"#clock");
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MenuBarTestAccess::ScreenToClientLParam(bar, clockPt));
        ASSERT_EQ(GetCapture(), hwnd);
    }
    EXPECT_EQ(GetCapture(), nullptr);
}

} // namespace atrium
