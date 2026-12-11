"""Run a Windows build or benchmark hidden and record console-show events on the input desktop."""
import ctypes as ct
from ctypes import wintypes as wt
import json
from pathlib import Path
import subprocess
import sys
import time


def main(report_path, log_path, command):
    user = ct.WinDLL("user32", use_last_error=True)
    user.OpenInputDesktop.restype = wt.HANDLE
    user.GetThreadDesktop.restype = wt.HANDLE
    user.GetForegroundWindow.restype = wt.HWND
    user.GetClassNameW.argtypes = [wt.HWND, wt.LPWSTR, ct.c_int]
    user.SetThreadDesktop.argtypes = [wt.HANDLE]
    user.CloseDesktop.argtypes = [wt.HANDLE]
    original = user.GetThreadDesktop(ct.windll.kernel32.GetCurrentThreadId())
    desktop = user.OpenInputDesktop(0, False, 0x0001 | 0x0008 | 0x0040)
    if not desktop or not user.SetThreadDesktop(desktop):
        raise ct.WinError(ct.get_last_error())
    name = ct.create_unicode_buffer(256)
    size = wt.DWORD()
    if not user.GetUserObjectInformationW(wt.HANDLE(desktop), 2, name, ct.sizeof(name), ct.byref(size)):
        raise ct.WinError(ct.get_last_error())
    classes = {"ConsoleWindowClass", "CASCADIA_HOSTING_WINDOW_CLASS", "PseudoConsoleWindow"}
    events = []
    viewports = []
    foreground_events = []
    known = {}
    callback_type = ct.WINFUNCTYPE(None, wt.HANDLE, wt.DWORD, wt.HWND, wt.LONG, wt.LONG, wt.DWORD, wt.DWORD)

    @callback_type
    def record(_hook, event, hwnd, obj, child, _tid, timestamp):
        if not hwnd or obj or child:
            return
        if event == 0x8001:  # EVENT_OBJECT_DESTROY
            known.pop(hwnd, None)
            return
        cls = ct.create_unicode_buffer(128)
        user.GetClassNameW(hwnd, cls, len(cls))
        if cls.value in classes or cls.value == "UECapBenchWnd":
            known[hwnd] = cls.value
        if event == 0x0003 and hwnd in known:  # EVENT_SYSTEM_FOREGROUND
            foreground_events.append({"class": known[hwnd], "time_ms": timestamp})
        elif event == 0x8002 and hwnd in known:  # EVENT_OBJECT_SHOW, including non-activating consoles
            target = viewports if known[hwnd] == "UECapBenchWnd" else events
            target.append({"class": known[hwnd], "time_ms": timestamp})

    user.SetWinEventHook.argtypes = [wt.DWORD, wt.DWORD, wt.HMODULE, callback_type, wt.DWORD, wt.DWORD, wt.DWORD]
    user.SetWinEventHook.restype = wt.HANDLE
    hook = user.SetWinEventHook(0x8000, 0x8002, None, record, 0, 0, 2)
    if not hook:
        raise ct.WinError(ct.get_last_error())
    activation_hook = user.SetWinEventHook(3, 3, None, record, 0, 0, 2)
    if not activation_hook:
        raise ct.WinError(ct.get_last_error())
    msg = wt.MSG()

    def pump():
        while user.PeekMessageW(ct.byref(msg), None, 0, 0, 1):
            user.TranslateMessage(ct.byref(msg))
            user.DispatchMessageW(ct.byref(msg))

    try:
        start = time.monotonic()
        foreground = user.GetForegroundWindow()
        with Path(log_path).open("wb") as log, subprocess.Popen(
            command, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NO_WINDOW, close_fds=True,
        ) as proc:
            while proc.poll() is None:
                pump()
                time.sleep(.01)
        # The out-of-context hook queues events to this thread in generation order.
        for _ in range(10):
            pump()
            time.sleep(.01)
        report = {"desktop": name.value, "console_show_events": events,
                  "benchmark_window_show_events": viewports,
                  "console_or_benchmark_foreground_events": foreground_events,
                  "foreground_same_at_exit": foreground == user.GetForegroundWindow(),
                  "elapsed_s": round(time.monotonic() - start, 3), "exit_code": proc.returncode}
        Path(report_path).write_text(json.dumps(report, indent=2), encoding="utf-8")
        return proc.returncode if proc.returncode else int(bool(events or viewports or foreground_events))
    finally:
        user.UnhookWinEvent(wt.HANDLE(hook))
        user.UnhookWinEvent(wt.HANDLE(activation_hook))
        user.SetThreadDesktop(original)
        user.CloseDesktop(desktop)


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1], sys.argv[2], sys.argv[3:]))
