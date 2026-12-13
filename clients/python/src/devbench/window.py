"""The game's window: bring it to the front for a while and give the foreground back after, on Windows.

Flat Fallout 4's first new game from the main menu does not start its world while its window is in the background,
even with bAlwaysActive on: the screen stays faded to black and game time does not move until the window comes to the
front. Elsewhere, and off Windows, these do nothing.
"""

from __future__ import annotations

import ctypes
import sys
import time
from collections.abc import Iterator
from contextlib import contextmanager


def _user32() -> ctypes.WinDLL | None:
    return ctypes.WinDLL("user32", use_last_error=True) if sys.platform == "win32" else None


def window_of(pid: int) -> int | None:
    """
    The main window of a process: its first visible top-level window with no owner. None when it has none, or off
    Windows.
    """
    user32 = _user32()
    if user32 is None:
        return None
    from ctypes import wintypes

    found: list[int] = []
    callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def visit(hwnd: int, _: int) -> bool:
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(wintypes.HWND(hwnd), ctypes.byref(owner))
        if (
            owner.value == pid
            and user32.IsWindowVisible(wintypes.HWND(hwnd))
            and not user32.GetWindow(wintypes.HWND(hwnd), 4)
        ):
            found.append(hwnd)
            return False
        return True

    user32.EnumWindows(callback_type(visit), 0)
    return found[0] if found else None


def foreground() -> int | None:
    """The window in the foreground now, None when there is none, or off Windows."""
    user32 = _user32()
    if user32 is None:
        return None
    from ctypes import wintypes

    user32.GetForegroundWindow.restype = wintypes.HWND
    return user32.GetForegroundWindow() or None


def bring_to_front(hwnd: int, settle: float = 1.0) -> bool:
    """
    Make a window the foreground one, and return whether it became it within settle seconds: a full-screen game's
    switch lands a moment after the call. Windows refuses the foreground to a process that does not hold it, so this
    thread joins the input of the window in front for the switch; no key or click is sent.
    """
    user32 = _user32()
    if user32 is None:
        return False
    from ctypes import wintypes

    user32.GetForegroundWindow.restype = wintypes.HWND
    kernel32 = ctypes.WinDLL("kernel32")
    current = user32.GetForegroundWindow()
    front_thread = user32.GetWindowThreadProcessId(wintypes.HWND(current), None) if current else 0
    this_thread = kernel32.GetCurrentThreadId()
    attached = (
        bool(front_thread) and front_thread != this_thread and user32.AttachThreadInput(this_thread, front_thread, True)
    )
    try:
        if user32.IsIconic(wintypes.HWND(hwnd)):
            user32.ShowWindow(wintypes.HWND(hwnd), 9)  # SW_RESTORE, for a minimized window only: it un-maximizes
        user32.BringWindowToTop(wintypes.HWND(hwnd))
        user32.SetForegroundWindow(wintypes.HWND(hwnd))
    finally:
        if attached:
            user32.AttachThreadInput(this_thread, front_thread, False)
    deadline = time.monotonic() + settle
    while foreground() != hwnd:
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.05)
    return True


@contextmanager
def in_front(pid: int) -> Iterator[bool]:
    """
    Bring the process's main window to the front for the block, and give the foreground back to the window that had
    it after. Yields whether the window got the foreground: False when the process has no window, Windows refused, or
    off Windows.
    """
    hwnd = window_of(pid)
    before = foreground()
    switched = hwnd is not None and before != hwnd
    brought = switched and bring_to_front(hwnd)
    try:
        yield brought or (hwnd is not None and before == hwnd)
    finally:
        # given back after any attempt: a switch that landed after bring_to_front stopped looking is still a switch
        if switched and before is not None and foreground() != before:
            bring_to_front(before)
