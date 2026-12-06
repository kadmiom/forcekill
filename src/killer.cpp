#include "killer.h"

#include <tlhelp32.h>
#include <windows.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "log.h"
#include "process_info.h"
#include "text.h"

namespace {

// Interactive-session processes Windows cannot lose. Killing these crashes or
// logs the user out, so they are refused regardless of settings.
const wchar_t* const kAlwaysProtected[] = {
    L"system",        L"registry",   L"smss.exe",     L"csrss.exe",   L"wininit.exe",
    L"winlogon.exe",  L"services.exe", L"lsass.exe",  L"lsaiso.exe",  L"fontdrvhost.exe",
    L"memcompression",
};

using IsProcessCriticalFn = BOOL(WINAPI*)(HANDLE, PBOOL);

IsProcessCriticalFn CriticalProcessFn() {
    static const IsProcessCriticalFn fn = []() -> IsProcessCriticalFn {
        HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        if (!kernel)
            return nullptr;
        return reinterpret_cast<IsProcessCriticalFn>(
            reinterpret_cast<void*>(GetProcAddress(kernel, "IsProcessCritical")));
    }();
    return fn;
}

std::wstring BaseName(const std::wstring& path) {
    const size_t position = path.find_last_of(L"\\/");
    return position == std::wstring::npos ? path : path.substr(position + 1);
}

bool QueryImagePath(DWORD pid, std::wstring* path) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return false;

    std::vector<wchar_t> buffer(1024);
    bool ok = false;
    for (;;) {
        DWORD size = static_cast<DWORD>(buffer.size());
        if (QueryFullProcessImageNameW(process, 0, buffer.data(), &size)) {
            path->assign(buffer.data(), size);
            ok = true;
            break;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || buffer.size() >= 65536)
            break;
        buffer.resize(buffer.size() * 2);
    }

    CloseHandle(process);
    return ok;
}

bool IsAlwaysProtected(const std::wstring& processName) {
    const std::wstring lowered = text::ToLower(processName);
    for (const wchar_t* entry : kAlwaysProtected) {
        if (lowered == entry)
            return true;
    }
    return false;
}

bool IsCriticalProcess(DWORD pid) {
    const IsProcessCriticalFn fn = CriticalProcessFn();
    if (!fn)
        return false;

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return false;

    BOOL critical = FALSE;
    const BOOL queried = fn(process, &critical);
    CloseHandle(process);
    return queried && critical;
}

bool MatchesProtectedEntry(const std::wstring& entry, const std::wstring& processName,
                           const std::wstring& processPath, DWORD pid) {
    std::wstring value = text::ToLower(text::Trim(entry));
    if (value.empty())
        return false;

    if (value.find(L'\\') != std::wstring::npos || value.find(L'/') != std::wstring::npos)
        return !processPath.empty() && text::ToLower(processPath) == value;

    if (value.find(L'.') == std::wstring::npos)
        value += L".exe";

    if (!processName.empty() && text::ToLower(processName) == value)
        return true;

    // Entries may also be written as a bare pid for one-off protection.
    if (value.size() > 1 && value[0] == L'#' ) {
        const std::wstring digits = value.substr(1);
        return wcstoul(digits.c_str(), nullptr, 10) == pid;
    }
    return false;
}

bool MatchesAnyEntry(const std::vector<std::wstring>& entries, const std::wstring& processName,
                     const std::wstring& processPath, DWORD pid) {
    for (const std::wstring& entry : entries) {
        if (MatchesProtectedEntry(entry, processName, processPath, pid))
            return true;
    }
    return false;
}

// Breadth-first walk of the process snapshot, children before grandchildren.
std::vector<DWORD> Descendants(DWORD root) {
    std::vector<std::pair<DWORD, DWORD>> parentChild;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return {};

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            parentChild.emplace_back(entry.th32ProcessID, entry.th32ParentProcessID);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);

    std::vector<DWORD> result;
    std::vector<DWORD> frontier{root};
    while (!frontier.empty()) {
        std::vector<DWORD> next;
        for (DWORD parent : frontier) {
            for (const auto& pair : parentChild) {
                if (pair.second != parent || pair.first == parent || pair.first == 0)
                    continue;
                if (std::find(result.begin(), result.end(), pair.first) != result.end())
                    continue;
                result.push_back(pair.first);
                next.push_back(pair.first);
            }
        }
        frontier.swap(next);
    }
    return result;
}

std::wstring DirectoryOf(const std::wstring& path) {
    const size_t position = path.find_last_of(L"\\/");
    return position == std::wstring::npos ? std::wstring() : path.substr(0, position);
}

// One launch attempt loop: starts the executable with the given command line in
// the given directory, retrying while the dying image still holds its own file.
// The command line is rebuilt here because CreateProcessW may write to it.
bool Launch(const std::wstring& path, const std::wstring& commandLine, const std::wstring& directory,
            DWORD* errorCode) {
    std::wstring arguments = commandLine.empty() ? L"\"" + path + L"\"" : commandLine;

    for (int attempt = 0;; ++attempt) {
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};

        const BOOL created = CreateProcessW(path.c_str(), arguments.data(), nullptr, nullptr, FALSE, 0,
                                            nullptr, directory.empty() ? nullptr : directory.c_str(),
                                            &startup, &info);
        if (created) {
            CloseHandle(info.hThread);
            CloseHandle(info.hProcess);
            // The new window would otherwise open behind the one that has focus;
            // lending it our foreground right is the only way to help from here.
            AllowSetForegroundWindow(info.dwProcessId);
            *errorCode = ERROR_SUCCESS;
            return true;
        }

        *errorCode = GetLastError();
        // The dying image can still hold its own file for a moment, so give the
        // loader a few chances before reporting the failure.
        if (*errorCode != ERROR_SHARING_VIOLATION || attempt >= 9)
            return false;
        Sleep(50);
    }
}

// One line per relaunch, showing the captured values next to what was actually
// used, so a fallback that quietly drops the command line or the folder is
// visible in the log instead of only on screen for a moment.
void LogRelaunch(const KilledProcess& target, const std::wstring& usedDirectory, bool launched,
                 DWORD errorCode) {
    const std::wstring arguments = target.commandLine.empty()
                                       ? L"(none)"
                                       : L"\"" + text::Truncate(target.commandLine, 200) + L"\"";
    const wchar_t* directorySource =
        target.workingDirectory.empty()
            ? L"no working directory captured"
            : (usedDirectory == target.workingDirectory ? L"captured working directory"
                                                        : L"captured directory gone, used the exe's folder");
    const std::wstring result =
        launched ? L"started" : L"failed (error " + std::to_wstring(errorCode) + L")";
    applog::Write(L"Reopen: exe=%ls args=%ls dir=%ls (%ls) %ls", target.path.c_str(), arguments.c_str(),
                  usedDirectory.empty() ? L"(none)" : usedDirectory.c_str(), directorySource,
                  result.c_str());
}

bool TerminatePid(DWORD pid, DWORD* errorCode) {
    HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (!process) {
        if (errorCode)
            *errorCode = GetLastError();
        return false;
    }

    const BOOL terminated = TerminateProcess(process, 1);
    if (errorCode)
        *errorCode = terminated ? ERROR_SUCCESS : GetLastError();
    CloseHandle(process);
    return terminated != FALSE;
}

}  // namespace

std::wstring RefusalReason(DWORD pid, const std::wstring& processName, const std::wstring& processPath,
                           const std::vector<std::wstring>& protectedApps) {
    if (pid == 0 || pid == 4)
        return L"Refusing to touch a Windows kernel process.";
    // Ourselves by pid, which is what actually protects ForceKill. The list is a
    // list of apps to leave alone, not a place to name ourselves: matching it
    // against a constant here meant that protecting forcekill.exe stopped every
    // kill instead of only this one.
    if (pid == GetCurrentProcessId())
        return L"ForceKill does not terminate itself.";
    if (!processName.empty() && IsAlwaysProtected(processName))
        return processName + L" is a Windows system process - nothing was killed.";
    if (IsCriticalProcess(pid))
        return processName + L" is marked critical by Windows - nothing was killed.";
    for (const std::wstring& entry : protectedApps) {
        if (MatchesProtectedEntry(entry, processName, processPath, pid))
            return processName + L" is on your protected list - nothing was killed.";
    }
    return std::wstring();
}

bool RelaunchProcess(const KilledProcess& target, DWORD* errorCode) {
    if (target.path.empty()) {
        *errorCode = ERROR_FILE_NOT_FOUND;
        LogRelaunch(target, std::wstring(), false, *errorCode);
        return false;
    }

    const std::wstring exeDirectory = DirectoryOf(target.path);
    std::wstring directory = target.workingDirectory.empty() ? exeDirectory : target.workingDirectory;

    bool launched = Launch(target.path, target.commandLine, directory, errorCode);

    // The folder the app was started in may be gone by now. That should not stop
    // it from coming back, so retry once from the exe's own folder with the same
    // command line - which is what the plain relaunch would have done.
    if (!launched && *errorCode == ERROR_DIRECTORY && directory != exeDirectory) {
        directory = exeDirectory;
        launched = Launch(target.path, target.commandLine, directory, errorCode);
    }

    LogRelaunch(target, directory, launched, *errorCode);
    return launched;
}

KillOutcome KillForegroundWindow(const std::vector<std::wstring>& protectedApps,
                                 const std::vector<std::wstring>& noReopenApps, bool reopenAfterKill) {
    KillOutcome outcome;

    const HWND target = GetForegroundWindow();
    if (!target) {
        outcome.message = L"No foreground window to terminate.";
        return outcome;
    }
    if (target == GetShellWindow() || target == GetDesktopWindow()) {
        outcome.message = L"The desktop is not a killable window.";
        return outcome;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(target, &pid);
    outcome.pid = pid;

    std::wstring processPath;
    const bool havePath = pid > 0 && QueryImagePath(pid, &processPath);
    outcome.name = havePath ? BaseName(processPath) : (L"PID " + std::to_wstring(pid));

    const std::wstring refusal = RefusalReason(pid, outcome.name, processPath, protectedApps);
    if (!refusal.empty()) {
        outcome.message = refusal;
        return outcome;
    }

    // Read what the app needs to come back the way it was while it is still
    // alive: once it is terminated, its PEB is gone. Captured even when
    // reopening is switched off, so the tray can still start it again later.
    KilledProcess killed;
    if (havePath) {
        killed.path = processPath;
        killed.commandLine = process_info::CommandLine(pid);
        killed.workingDirectory = process_info::WorkingDirectory(pid);
    }

    for (DWORD child : Descendants(pid))
        TerminatePid(child, nullptr);

    DWORD errorCode = ERROR_SUCCESS;
    if (!TerminatePid(pid, &errorCode)) {
        if (errorCode == ERROR_ACCESS_DENIED) {
            outcome.message = outcome.name +
                              L" - access denied. Try \"Restart as administrator\" in the tray menu.";
        } else if (errorCode == ERROR_INVALID_PARAMETER) {
            outcome.message = outcome.name + L" had already exited.";
        } else {
            outcome.message = outcome.name + L" could not be terminated (error " +
                              std::to_wstring(errorCode) + L").";
        }
        return outcome;
    }

    outcome.ok = true;
    outcome.message = L"Terminated " + outcome.name + L" (PID " + std::to_wstring(pid) + L").";
    outcome.target = killed;

    // The never-reopen list only explains anything when the automatic reopen was
    // on; with it switched off nothing would have started the app anyway, so the
    // message must not blame the list. The target stays captured either way, so
    // the tray's explicit "Reopen last killed" can still undo the kill - that one
    // is a deliberate choice, not the setting at work.
    const bool reopenSkipped =
        reopenAfterKill && MatchesAnyEntry(noReopenApps, outcome.name, processPath, pid);

    if (reopenSkipped) {
        outcome.message += L" Left closed - " + outcome.name + L" is on the never-reopen list.";
    } else if (reopenAfterKill) {
        DWORD reopenError = ERROR_FILE_NOT_FOUND;
        if (RelaunchProcess(killed, &reopenError)) {
            outcome.reopened = true;
            outcome.message += killed.commandLine.empty() ? L" Reopened it."
                                                         : L" Reopened it with its original command line.";
        } else {
            outcome.message += L" Reopening it failed (error " + std::to_wstring(reopenError) + L").";
        }
    }
    return outcome;
}
