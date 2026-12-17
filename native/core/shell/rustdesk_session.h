// Interpret the hosted RustDesk tray indicator and debounce brief disconnects.
#pragma once

#include <cstdint>
#include <string_view>
#include <windows.h>

namespace atrium {

// RustDesk 1.5.5 src/tray.rs puts the controlled session count on line two.
// This can include pending requests or transfers. Never use a cached Explorer record.
inline bool RustDeskSessionTip(std::wstring_view exe, std::wstring_view tip)
{
    const auto name = exe.substr(exe.find_last_of(L"\\/") + 1);
    if (name.size() != 12 || CompareStringOrdinal(name.data(), static_cast<int>(name.size()), L"rustdesk.exe", 12, TRUE) != CSTR_EQUAL)
        return false;
    const auto line = tip.find(L'\n');
    if (!tip.starts_with(L"RustDesk - ") || line == std::wstring_view::npos)
        return false;
    return tip.substr(line + 1).find_first_of(L"123456789") != std::wstring_view::npos;
}

struct RustDeskSession {
    uint64_t releaseAt = 0;
    bool active = false;

    bool Update(bool enabled, bool present, uint64_t now)
    {
        if (!enabled || present) {
            active = enabled && present;
            releaseAt = 0;
        } else if (active) {
            if (!releaseAt)
                releaseAt = now + 5000; // keep the compositor stable across brief reconnects
            if (now >= releaseAt) {
                active = false;
                releaseAt = 0;
            }
        }
        return active;
    }
};

} // namespace atrium
