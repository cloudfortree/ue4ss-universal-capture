#include "window_guard.h"

#include <cstring>
#include <cwchar>

namespace uecap {

namespace {

std::string WideToUtf8Win(const wchar_t* wstr) {
    if (!wstr || !*wstr) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len, nullptr, nullptr);
    return out;
}

struct EnumWinCtx {
    DWORD targetPid = 0;
    HWND  bestHwnd  = nullptr;
    int   bestScore = -1;
};

HWND PrecedingWindowGroup(HWND hwnd) {
    // Owned popups (including Win32's IME window) travel with their owner.
    // The first independent predecessor is a stable insertion point for that group.
    for (HWND prev = GetWindow(hwnd, GW_HWNDPREV); prev; prev = GetWindow(prev, GW_HWNDPREV)) {
        HWND owner = GetWindow(prev, GW_OWNER);
        while (owner && owner != hwnd) owner = GetWindow(owner, GW_OWNER);
        if (!owner) return prev;
    }
    return nullptr;
}

BOOL CALLBACK EnumGameWinProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumWinCtx*>(lParam);
    DWORD winPid = 0;
    GetWindowThreadProcessId(hwnd, &winPid);
    if (winPid != ctx->targetPid) return TRUE;

    wchar_t cls[128]{};
    GetClassNameW(hwnd, cls, 127);

    // Exclude console, IME, DDE, and internal dummy probe windows
    if (std::wcscmp(cls, L"ConsoleWindowClass") == 0 ||
        std::wcscmp(cls, L"PseudoConsoleWindow") == 0 ||
        std::wcscmp(cls, L"IME") == 0 ||
        std::wcscmp(cls, L"MSCTFIME UI") == 0 ||
        std::wcscmp(cls, L"UECapDummyWndCls") == 0) {
        return TRUE;
    }

    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;

    int score = 0;
    if (std::wcscmp(cls, L"UnrealWindow") == 0) {
        score += 1000000;
    } else if (std::wcsstr(cls, L"Unreal") != nullptr || std::wcsstr(cls, L"SDL_app") != nullptr) {
        score += 500000;
    }
    if (GetWindow(hwnd, GW_OWNER) == nullptr) {
        score += 10000;
    }
    if (IsWindowVisible(hwnd)) {
        score += 2000;
    }
    if (w >= 64 && h >= 64) {
        score += (w * h) / 1000;
    }

    if (score > ctx->bestScore) {
        ctx->bestScore = score;
        ctx->bestHwnd  = hwnd;
    }
    return TRUE;
}

WindowStatus PopulateWindowStatus(HWND hwnd, const std::string& appliedMode) {
    WindowStatus st{};
    st.appliedMode = appliedMode;
    if (!hwnd || !IsWindow(hwnd)) return st;

    st.found      = true;
    st.hwnd       = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
    st.visible    = (IsWindowVisible(hwnd) != FALSE);
    st.iconic     = (IsIconic(hwnd) != FALSE);
    st.foreground = (GetForegroundWindow() == hwnd);

    RECT rc{};
    if (GetClientRect(hwnd, &rc)) {
        st.width  = rc.right - rc.left;
        st.height = rc.bottom - rc.top;
    }

    wchar_t cls[128]{};
    GetClassNameW(hwnd, cls, 127);
    st.className = WideToUtf8Win(cls);

    wchar_t title[256]{};
    // GetWindowTextW sends WM_GETTEXT synchronously for in-process windows. The
    // window owner can itself be the RPC client waiting for this status reply.
    using CachedCaption = int (WINAPI*)(HWND, LPWSTR, int);
    static const auto cachedCaption = reinterpret_cast<CachedCaption>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "InternalGetWindowText"));
    if (cachedCaption && cachedCaption(hwnd, title, _countof(title)) > 0)
        st.title = WideToUtf8Win(title);
    return st;
}

} // namespace

HWND WindowGuard::ResolveTargetWindow(HWND preferredHwnd, uint32_t pid) const {
    const DWORD targetPid = (pid == 0) ? GetCurrentProcessId() : pid;
    if (preferredHwnd && IsWindow(preferredHwnd)) {
        DWORD wpid = 0;
        GetWindowThreadProcessId(preferredHwnd, &wpid);
        if (wpid == targetPid) {
            HWND root = GetAncestor(preferredHwnd, GA_ROOT);
            return (root && IsWindow(root)) ? root : preferredHwnd;
        }
    }
    EnumWinCtx ctx{};
    ctx.targetPid = targetPid;
    EnumWindows(EnumGameWinProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.bestHwnd;
}

WindowStatus WindowGuard::Query(HWND preferredSwapChainHwnd, uint32_t pid) const {
    HWND hwnd = ResolveTargetWindow(preferredSwapChainHwnd, pid);
    return PopulateWindowStatus(hwnd, "query");
}

WindowStatus WindowGuard::ApplyMode(const std::string& mode, HWND preferredSwapChainHwnd, bool forceEvenIfForeground) {
    const std::string effMode = mode.empty() ? "keep" : mode;
    HWND hwnd = ResolveTargetWindow(preferredSwapChainHwnd, GetCurrentProcessId());
    if (effMode != "restore" && (!hwnd || !IsWindow(hwnd) || effMode == "keep" || effMode == "query")) {
        return PopulateWindowStatus(hwnd, effMode);
    }

    if (effMode == "restore") {
        bool doIconic = false;
        bool doHide   = false;
        HWND saved = nullptr, previous = nullptr;
        bool restoreOrder = false, wasTopmost = false;
        AcquireSRWLockExclusive(&m_lock);
        if (m_hasSavedState && m_savedHwnd && IsWindow(m_savedHwnd)) {
            saved = m_savedHwnd;
            previous = m_precedingWindow;
            restoreOrder = m_changedZOrder;
            wasTopmost = m_wasTopmost;
            m_changedZOrder = false;
            doIconic        = m_wasIconic;
            doHide          = !m_wasVisible && !m_wasIconic;
            m_hasSavedState = false;
            m_savedHwnd     = nullptr;
        }
        ReleaseSRWLockExclusive(&m_lock);

        if (saved) {
            if (restoreOrder) {
                constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
                if (wasTopmost) SetWindowPos(saved, HWND_TOPMOST, 0, 0, 0, 0, flags);
                const bool sameBand = IsWindow(previous) &&
                    ((GetWindowLongPtrW(previous, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) == wasTopmost;
                SetWindowPos(saved, sameBand ? previous : (wasTopmost ? HWND_TOPMOST : HWND_TOP), 0, 0, 0, 0, flags);
            }
            if (doIconic) {
                ShowWindowAsync(saved, SW_SHOWMINNOACTIVE);
            } else if (doHide) {
                ShowWindowAsync(saved, SW_HIDE);
            }
            hwnd = saved;
        }
        return PopulateWindowStatus(hwnd, "restore");
    }

    bool actionOk      = true;
    bool zorderApplied = false;
    if (effMode == "unocclude_bottom" || effMode == "unocclude_noactivate") {
        const bool curIconic  = (IsIconic(hwnd) != FALSE);
        const bool curVisible = (IsWindowVisible(hwnd) != FALSE);
        const bool isFg       = (GetForegroundWindow() == hwnd);

        AcquireSRWLockExclusive(&m_lock);
        if (!m_hasSavedState) {
            m_savedHwnd = hwnd;
            m_wasIconic     = curIconic;
            m_wasVisible    = curVisible;
            m_hasSavedState = true;
        }
        if (effMode == "unocclude_bottom" && (!isFg || forceEvenIfForeground) && !m_changedZOrder) {
            m_precedingWindow = PrecedingWindowGroup(hwnd);
            m_wasTopmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
            m_changedZOrder = true;
        }
        ReleaseSRWLockExclusive(&m_lock);

        const bool sameThread = (GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId());
        if (curIconic || !curVisible) {
            if (sameThread) {
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            } else {
                ShowWindowAsync(hwnd, SW_SHOWNOACTIVATE);
            }
        }
        if (effMode == "unocclude_bottom" && (!isFg || forceEvenIfForeground)) {
            const UINT swpFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW |
                                  (sameThread ? 0u : SWP_ASYNCWINDOWPOS);
            const BOOL swpOk = SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, swpFlags);
            if (swpOk && !sameThread) {
                for (int i = 0; i < 30; ++i) {
                    if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) break;
                    Sleep(5);
                }
            }
            const bool visibleNow = (IsWindowVisible(hwnd) != FALSE) && (IsIconic(hwnd) == FALSE);
            const bool notTopmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0;
            actionOk      = (swpOk != FALSE) && visibleNow;
            // SWP_ASYNCWINDOWPOS only posts cross-thread; never report synchronous zorder completion unless confirmed on thread.
            zorderApplied = sameThread && actionOk && notTopmost;
        } else if (curIconic || !curVisible) {
            if (!sameThread) {
                for (int i = 0; i < 30; ++i) {
                    if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) break;
                    Sleep(5);
                }
            }
            actionOk = (IsWindowVisible(hwnd) != FALSE) && (IsIconic(hwnd) == FALSE);
        }
    }

    WindowStatus st = PopulateWindowStatus(hwnd, effMode);
    st.actionOk      = actionOk;
    st.zorderApplied = zorderApplied;
    return st;
}

} // namespace uecap
