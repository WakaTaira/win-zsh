"""zsh/watch の検査に使う、ログオン中の利用者の一覧。"""

from __future__ import annotations

import ctypes
from ctypes import wintypes

WTS_USER_NAME = 5


class SessionInfo(ctypes.Structure):
    _fields_ = [
        ("id", wintypes.DWORD),
        ("station", wintypes.LPWSTR),
        ("state", ctypes.c_int),
    ]


def user_of(wts: ctypes.WinDLL, session: int) -> str:
    name, size = wintypes.LPWSTR(), wintypes.DWORD()
    if not wts.WTSQuerySessionInformationW(
        None, session, WTS_USER_NAME, ctypes.byref(name), ctypes.byref(size)
    ):
        return ""
    text = name.value or ""
    wts.WTSFreeMemory(name)
    return text


def logged_on_users() -> list[str]:
    """「利用者名 session番号」の一覧を返す。"""
    wts = ctypes.WinDLL("wtsapi32", use_last_error=True)
    sessions, count = ctypes.POINTER(SessionInfo)(), wintypes.DWORD()
    if not wts.WTSEnumerateSessionsW(
        None, 0, 1, ctypes.byref(sessions), ctypes.byref(count)
    ):
        raise ctypes.WinError(ctypes.get_last_error())
    ids = [sessions[i].id for i in range(count.value)]
    wts.WTSFreeMemory(sessions)
    return sorted(f"{user_of(wts, i)} session{i}" for i in ids if user_of(wts, i))
