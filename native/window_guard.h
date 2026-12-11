#pragma once

#include <windows.h>
#include <stdint.h>
#include <string>

namespace uecap {

struct WindowStatus {
    bool        found         = false;
    bool        actionOk      = true;
    bool        zorderApplied = false;
    uint64_t    hwnd          = 0;
    bool        visible    = false;
    bool        iconic     = false;
    bool        foreground = false;
    int         width      = 0;
    int         height     = 0;
    std::string className;
    std::string title;
    std::string appliedMode = "keep";
};

// Parameterized, zero-intrusion-by-default game window helper (`USER32.dll` only):
//   - "keep" / "query": inspect window state only without touching visibility or z-order.
//   - "unocclude_noactivate": un-minimize / show hidden game window via `SW_SHOWNOACTIVATE` without stealing focus.
//   - "unocclude_bottom": un-minimize via `SW_SHOWNOACTIVATE` and push to `HWND_BOTTOM` so DWM never throttles
//     `Present` with `DXGI_STATUS_OCCLUDED` while keeping the user's desktop completely undisturbed.
//   - "restore": restore pre-session iconic/hidden state if modified by `unocclude_*` in this process.
class WindowGuard {
public:
    WindowStatus Query(HWND preferredSwapChainHwnd = nullptr, uint32_t pid = 0) const;
    WindowStatus ApplyMode(const std::string& mode, HWND preferredSwapChainHwnd = nullptr, bool forceEvenIfForeground = false);

private:
    HWND ResolveTargetWindow(HWND preferredHwnd, uint32_t pid) const;

    mutable SRWLOCK m_lock              = SRWLOCK_INIT;
    HWND            m_savedHwnd         = nullptr;
    bool            m_hasSavedState     = false;
    HWND            m_precedingWindow   = nullptr;
    bool            m_wasTopmost       = false;
    bool            m_changedZOrder     = false;
    bool            m_wasIconic         = false;
    bool            m_wasVisible        = true;
};

} // namespace uecap
