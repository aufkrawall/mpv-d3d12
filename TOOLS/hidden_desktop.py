#!/usr/bin/env python3
"""Run a program, and all that it starts, on a desktop that is never shown.

    python TOOLS/hidden_desktop.py <command> [arguments...]

A Win32 desktop (as used for the login screen) has its own windows, focus and
foreground window. Windows on it can not show up on the screen, and can not take the
focus from the desktop that is in use, but behave normally otherwise: they get
resized, minimized and activated, and their presents wait for the refreshes of the
display. This has nothing to do with the virtual desktops of the task view.
"""

from __future__ import annotations

import ctypes
import os
import subprocess
import sys

AVAILABLE = sys.platform == "win32"

if AVAILABLE:
    from ctypes import wintypes

    class _StartupInfo(ctypes.Structure):
        _fields_ = [
            ("cb", wintypes.DWORD),
            ("lpReserved", wintypes.LPWSTR),
            ("lpDesktop", wintypes.LPWSTR),
            ("lpTitle", wintypes.LPWSTR),
            *((name, wintypes.DWORD) for name in (
                "dwX", "dwY", "dwXSize", "dwYSize", "dwXCountChars",
                "dwYCountChars", "dwFillAttribute", "dwFlags")),
            ("wShowWindow", wintypes.WORD),
            ("cbReserved2", wintypes.WORD),
            ("lpReserved2", ctypes.c_void_p),
            ("hStdInput", wintypes.HANDLE),
            ("hStdOutput", wintypes.HANDLE),
            ("hStdError", wintypes.HANDLE),
        ]

    class _ProcessInformation(ctypes.Structure):
        _fields_ = [
            ("hProcess", wintypes.HANDLE),
            ("hThread", wintypes.HANDLE),
            ("dwProcessId", wintypes.DWORD),
            ("dwThreadId", wintypes.DWORD),
        ]

    class _JobLimits(ctypes.Structure):
        # JOBOBJECT_EXTENDED_LIMIT_INFORMATION
        _fields_ = [
            ("PerProcessUserTimeLimit", ctypes.c_longlong),
            ("PerJobUserTimeLimit", ctypes.c_longlong),
            ("LimitFlags", wintypes.DWORD),
            ("MinimumWorkingSetSize", ctypes.c_size_t),
            ("MaximumWorkingSetSize", ctypes.c_size_t),
            ("ActiveProcessLimit", wintypes.DWORD),
            ("Affinity", ctypes.c_size_t),
            ("PriorityClass", wintypes.DWORD),
            ("SchedulingClass", wintypes.DWORD),
            ("IoInfo", ctypes.c_ulonglong * 6),
            ("ProcessMemoryLimit", ctypes.c_size_t),
            ("JobMemoryLimit", ctypes.c_size_t),
            ("PeakProcessMemoryUsed", ctypes.c_size_t),
            ("PeakJobMemoryUsed", ctypes.c_size_t),
        ]

    STARTF_USESTDHANDLES = 0x100
    CREATE_SUSPENDED = 0x4
    GENERIC_ALL = 0x10000000
    HANDLE_FLAG_INHERIT = 1
    JOB_KILL_ON_CLOSE = 0x2000
    JOB_EXTENDED_LIMITS = 9

    _user32 = ctypes.WinDLL("user32", use_last_error=True)
    _kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _user32.CreateDesktopW.restype = wintypes.HANDLE
    _user32.CreateDesktopW.argtypes = (
        wintypes.LPCWSTR, wintypes.LPCWSTR, ctypes.c_void_p, wintypes.DWORD,
        wintypes.DWORD, ctypes.c_void_p)
    _user32.CloseDesktop.argtypes = (wintypes.HANDLE,)
    _kernel32.GetStdHandle.restype = wintypes.HANDLE
    _kernel32.GetStdHandle.argtypes = (wintypes.DWORD,)
    _kernel32.SetHandleInformation.argtypes = (
        wintypes.HANDLE, wintypes.DWORD, wintypes.DWORD)
    _kernel32.CreateJobObjectW.restype = wintypes.HANDLE
    _kernel32.CreateJobObjectW.argtypes = (ctypes.c_void_p, wintypes.LPCWSTR)
    _kernel32.SetInformationJobObject.argtypes = (
        wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD)
    _kernel32.AssignProcessToJobObject.argtypes = (
        wintypes.HANDLE, wintypes.HANDLE)
    _kernel32.ResumeThread.argtypes = (wintypes.HANDLE,)
    _kernel32.TerminateProcess.argtypes = (wintypes.HANDLE, wintypes.UINT)
    _kernel32.WaitForSingleObject.argtypes = (wintypes.HANDLE, wintypes.DWORD)
    _kernel32.GetExitCodeProcess.argtypes = (
        wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD))
    _kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)


def _check(result: object) -> object:
    if not result:
        raise ctypes.WinError(ctypes.get_last_error())
    return result


def run(command: list[str]) -> int:
    """Run the command and return its exit code. It shares our standard handles, and
    does not outlive this process."""
    desktop = _check(_user32.CreateDesktopW(
        f"mpv-tests-{os.getpid()}", None, None, 0, GENERIC_ALL, None))
    job = _check(_kernel32.CreateJobObjectW(None, None))
    process = _ProcessInformation()
    try:
        limits = _JobLimits(LimitFlags=JOB_KILL_ON_CLOSE)
        _check(_kernel32.SetInformationJobObject(
            job, JOB_EXTENDED_LIMITS, ctypes.byref(limits), ctypes.sizeof(limits)))

        startup = _StartupInfo(cb=ctypes.sizeof(_StartupInfo),
                               lpDesktop=f"mpv-tests-{os.getpid()}",
                               dwFlags=STARTF_USESTDHANDLES)
        for name, number in (("hStdInput", -10), ("hStdOutput", -11),
                             ("hStdError", -12)):
            handle = _kernel32.GetStdHandle(number & 0xFFFFFFFF)
            if handle:
                _kernel32.SetHandleInformation(
                    handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)
            setattr(startup, name, handle)

        line = ctypes.create_unicode_buffer(subprocess.list2cmdline(command))
        _check(_kernel32.CreateProcessW(
            None, line, None, None, True, CREATE_SUSPENDED, None, None,
            ctypes.byref(startup), ctypes.byref(process)))
        if not _kernel32.AssignProcessToJobObject(job, process.hProcess):
            error = ctypes.WinError(ctypes.get_last_error())
            _kernel32.TerminateProcess(process.hProcess, 1)
            raise error
        _kernel32.ResumeThread(process.hThread)

        # In slices, or Ctrl+C would not get through.
        while _kernel32.WaitForSingleObject(process.hProcess, 200):
            pass
        code = wintypes.DWORD()
        _check(_kernel32.GetExitCodeProcess(process.hProcess, ctypes.byref(code)))
        return code.value
    finally:
        for handle in (process.hThread, process.hProcess, job):
            if handle:
                _kernel32.CloseHandle(handle)
        _user32.CloseDesktop(desktop)


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    if not AVAILABLE:
        sys.exit("hidden desktops only exist on Windows")
    sys.exit(run(sys.argv[1:]))
