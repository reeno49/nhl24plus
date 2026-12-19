// SPDX-FileCopyrightText: Copyright 2026 NHL 24+
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef _WIN32

#include <string>
#include <vector>
#include <windows.h>
#include "core/restart_host.h"

namespace RestartHost {

namespace {

constexpr const wchar_t* Marker = L"NHLPORT_HOSTED";

thread_local HHOOK hook;
thread_local const wchar_t* yes_text;
thread_local const wchar_t* no_text;

/// Renames the buttons of a Yes/No box as it opens, and makes them fit.
LRESULT CALLBACK OnBoxOpens(int code, WPARAM wparam, LPARAM lparam) {
    const HHOOK self = hook;
    if (code == HCBT_ACTIVATE) {
        const HWND box = reinterpret_cast<HWND>(wparam);
        const HWND yes = GetDlgItem(box, IDYES);
        const HWND no = GetDlgItem(box, IDNO);
        if (yes && no) {
            UnhookWindowsHookEx(hook);
            RECT client{}, button{};
            GetClientRect(box, &client);
            GetWindowRect(yes, &button);
            MapWindowPoints(nullptr, box, reinterpret_cast<POINT*>(&button), 2);
            const int height = button.bottom - button.top;
            const int gap = height / 3;
            const HDC dc = GetDC(box);
            const auto font = reinterpret_cast<HFONT>(SendMessageW(yes, WM_GETFONT, 0, 0));
            const HGDIOBJ before = font ? SelectObject(dc, font) : nullptr;
            const auto width = [&](const wchar_t* text) {
                SIZE size{};
                GetTextExtentPoint32W(dc, text, lstrlenW(text), &size);
                return static_cast<int>(size.cx) + height;
            };
            const int no_width = width(no_text);
            const int yes_width = width(yes_text);
            if (before) {
                SelectObject(dc, before);
            }
            ReleaseDC(box, dc);
            const int no_left = client.right - gap - no_width;
            SetWindowTextW(yes, yes_text);
            SetWindowTextW(no, no_text);
            MoveWindow(no, no_left, button.top, no_width, height, TRUE);
            MoveWindow(yes, no_left - gap - yes_width, button.top, yes_width, height, TRUE);
        }
    }
    return CallNextHookEx(self, code, wparam, lparam);
}

bool Start(HANDLE job, PROCESS_INFORMATION& process) {
    std::vector<wchar_t> program(32768);
    const DWORD length =
        GetModuleFileNameW(nullptr, program.data(), static_cast<DWORD>(program.size()));
    if (length == 0 || length >= program.size()) {
        return false;
    }
    std::wstring command = GetCommandLineW();
    STARTUPINFOW own{}, info{};
    GetStartupInfoW(&own);
    info.cb = sizeof(info);
    info.dwFlags = own.dwFlags & (STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES);
    info.wShowWindow = own.wShowWindow;
    info.hStdInput = own.hStdInput;
    info.hStdOutput = own.hStdOutput;
    info.hStdError = own.hStdError;
    if (!CreateProcessW(program.data(), command.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED,
                        nullptr, nullptr, &info, &process)) {
        return false;
    }
    if (job) {
        AssignProcessToJobObject(job, process.hProcess);
    }
    AllowSetForegroundWindow(process.dwProcessId);
    ResumeThread(process.hThread);
    CloseHandle(process.hThread);
    return true;
}

} // namespace

bool IsHosted() {
    return GetEnvironmentVariableW(Marker, nullptr, 0) != 0;
}

std::optional<int> Run() {
    SetEnvironmentVariableW(Marker, L"1");
    // Closing this process, as RecompLauncher's Close Game does, closes the game too.
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    }
    PROCESS_INFORMATION process{};
    if (!Start(job, process)) {
        SetEnvironmentVariableW(Marker, nullptr);
        if (job) {
            CloseHandle(job);
        }
        return std::nullopt;
    }
    while (true) {
        WaitForSingleObject(process.hProcess, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hProcess);
        if (code != RestartCode) {
            // The game can also have handed over to a process of its own.
            JOBOBJECT_BASIC_ACCOUNTING_INFORMATION state{};
            while (job &&
                   QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &state,
                                             sizeof(state), nullptr) &&
                   state.ActiveProcesses > 0) {
                Sleep(500);
            }
            return static_cast<int>(code);
        }
        if (!Start(job, process)) {
            MessageBoxW(nullptr, L"The game is closed. Press Play again to start it with the new roster.",
                        L"NHL 24+", MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
            return 0;
        }
    }
}

bool Ask(const wchar_t* title, const wchar_t* text, const wchar_t* yes, const wchar_t* no) {
    yes_text = yes;
    no_text = no;
    hook = SetWindowsHookExW(WH_CBT, OnBoxOpens, nullptr, GetCurrentThreadId());
    return MessageBoxW(nullptr, text, title,
                       MB_YESNO | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND) == IDYES;
}

} // namespace RestartHost

#endif
