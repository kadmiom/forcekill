#include "self_test.h"

#include <windows.h>

#include <string>

#include "killer.h"
#include "log.h"
#include "process_info.h"
#include "text.h"

namespace {

HANDLE g_console = INVALID_HANDLE_VALUE;
int g_failures = 0;

// The console we were started from is only there when run by hand; CI reads the
// log file instead.
void BorrowConsole() {
    if (!AttachConsole(ATTACH_PARENT_PROCESS))
        return;
    g_console =
        CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
}

void Say(const std::wstring& line) {
    applog::Write(L"Self-test: %ls", line.c_str());
    if (g_console == INVALID_HANDLE_VALUE)
        return;

    DWORD written = 0;
    const std::wstring text = line + L"\r\n";
    WriteConsoleW(g_console, text.c_str(), static_cast<DWORD>(text.size()), &written, nullptr);
}

void Check(bool ok, const std::wstring& text) {
    Say((ok ? L"  pass  " : L"  FAIL  ") + text);
    if (!ok)
        ++g_failures;
}

int Finish() {
    if (g_failures == 0) {
        Say(L"All self-test checks passed.");
        return 0;
    }
    Say(std::to_wstring(g_failures) +
        (g_failures == 1 ? L" self-test check failed." : L" self-test checks failed."));
    return 1;
}

std::wstring TempFolder() {
    wchar_t buffer[MAX_PATH] = {};
    const DWORD length = GetTempPathW(MAX_PATH, buffer);
    if (length == 0 || length >= static_cast<DWORD>(MAX_PATH))
        return std::wstring();
    return std::wstring(buffer, length) + L"ForceKillSelfTest-" +
           std::to_wstring(GetCurrentProcessId());
}

// The guards a kill runs before it touches anything. They take no window, so
// they can be checked here, and they are where a protected-list entry once
// stopped every kill: the entry itself was compared against "forcekill.exe"
// instead of the target being compared against the entry.
void CheckGuards() {
    Say(L"the safety guards a kill applies.");

    const std::wstring notepadPath = L"C:\\Windows\\System32\\notepad.exe";
    const DWORD otherPid = 4242;  // no process of ours; nothing here opens it

    Check(RefusalReason(otherPid, L"notepad.exe", notepadPath, {L"forcekill.exe"}).empty(),
          L"a forcekill.exe entry in the protected list does not block notepad.exe");
    Check(RefusalReason(otherPid, L"notepad.exe", notepadPath, {L"ForceKill.exe", L"explorer.exe"}).empty(),
          L"ForceKill in the protected list does not block another app");
    Check(!RefusalReason(otherPid, L"notepad.exe", notepadPath, {L"notepad"}).empty(),
          L"an app named in the protected list is still refused");
    Check(!RefusalReason(otherPid, L"notepad.exe", notepadPath, {L"  C:\\Windows\\System32\\notepad.exe  "}).empty(),
          L"a full path in the protected list is still refused");
    Check(!RefusalReason(GetCurrentProcessId(), L"forcekill.exe", L"", {}).empty(),
          L"ForceKill still refuses its own pid");
    Check(!RefusalReason(4, L"System", L"", {}).empty(), L"System (PID 4) is still refused");
}

std::wstring Shown(const std::wstring& value) {
    return value.empty() ? std::wstring(L"(empty)") : value;
}

// Windows stores a process's current directory with a trailing separator, so a
// child started in "...\ForceKillSelfTest-1234" reads back as
// "...\ForceKillSelfTest-1234\". The comparison drops that separator and only
// that, so a drive root keeps its single backslash and a different folder still
// fails.
std::wstring FolderForComparison(const std::wstring& path) {
    std::wstring trimmed = path;
    while (trimmed.size() > 3 && (trimmed.back() == L'\\' || trimmed.back() == L'/'))
        trimmed.pop_back();
    return text::ToLower(trimmed);
}

}  // namespace

int RunSelfTest() {
    BorrowConsole();
    CheckGuards();
    Say(L"reading a child's command line and working directory.");

    const std::wstring folder = TempFolder();
    Check(!folder.empty(), L"a temporary folder name is available");
    if (folder.empty())
        return Finish();

    const BOOL createdFolder = CreateDirectoryW(folder.c_str(), nullptr);
    const bool folderReady = createdFolder != FALSE || GetLastError() == ERROR_ALREADY_EXISTS;
    Check(folderReady, L"working directory " + folder);
    if (!folderReady)
        return Finish();

    wchar_t systemDirectory[MAX_PATH] = {};
    const UINT systemLength = GetSystemDirectoryW(systemDirectory, MAX_PATH);
    std::wstring childPath;
    if (systemLength > 0 && systemLength < static_cast<UINT>(MAX_PATH))
        childPath = std::wstring(systemDirectory, systemLength) + L"\\ping.exe";
    const bool haveChild =
        !childPath.empty() && GetFileAttributesW(childPath.c_str()) != INVALID_FILE_ATTRIBUTES;
    Check(haveChild, L"found " + Shown(childPath));
    if (!haveChild) {
        RemoveDirectoryW(folder.c_str());
        return Finish();
    }

    // A plain running child, in a folder that is not its own and with arguments
    // only it can have, so a guessed or stale read cannot pass.
    const std::wstring argumentsMarker = L"-n 30 127.0.0.1";
    std::wstring commandLine = L"\"" + childPath + L"\" " + argumentsMarker;

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    const BOOL created = CreateProcessW(childPath.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0,
                                        nullptr, folder.c_str(), &startup, &child);
    const DWORD createError = GetLastError();
    Check(created != FALSE, created ? L"started a child in that folder"
                                    : L"started a child in that folder (error " +
                                          std::to_wstring(createError) + L")");

    if (created) {
        // A runner that stops the child straight away (no ICMP, for instance)
        // must not be reported as a capture failure.
        if (WaitForSingleObject(child.hProcess, 0) != WAIT_TIMEOUT) {
            Check(false, L"the child is still running");
        } else {
            Check(true, L"the child is still running");

            const std::wstring capturedCommandLine = process_info::CommandLine(child.dwProcessId);
            const std::wstring capturedDirectory = process_info::WorkingDirectory(child.dwProcessId);
            Say(L"  captured: cmd=\"" + Shown(capturedCommandLine) + L"\" dir=\"" +
                Shown(capturedDirectory) + L"\"");

            Check(!capturedCommandLine.empty(), L"the command line came back");
            Check(text::ToLower(capturedCommandLine).find(text::ToLower(argumentsMarker)) !=
                      std::wstring::npos,
                  L"the command line contains " + argumentsMarker);
            Check(!capturedDirectory.empty(), L"the working directory came back");
            Check(FolderForComparison(capturedDirectory) == FolderForComparison(folder),
                  L"the working directory is " + folder);
        }

        TerminateProcess(child.hProcess, 1);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
    }

    RemoveDirectoryW(folder.c_str());
    return Finish();
}
