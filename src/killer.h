#pragma once

#include <windows.h>

#include <string>
#include <vector>

// What is needed to start a terminated process again the way it was. The
// command line and working directory are empty when they could not be read.
struct KilledProcess {
    std::wstring path;
    std::wstring commandLine;
    std::wstring workingDirectory;
};

struct KillOutcome {
    bool ok = false;
    DWORD pid = 0;
    std::wstring name;
    std::wstring message;  // user-facing, shown in the tray balloon
    KilledProcess target;  // the killed exe, path only when it was known
    bool reopened = false;  // already started again by the kill itself
};

// Starts a terminated process again from its captured command line and working
// directory, so an app opened on a folder, a file or a profile comes back the
// way it was; both may be empty. The fallback is a plain double-click in the
// exe's own folder, which is also where it retries when the recorded folder is
// gone. Returns false and sets errorCode on failure.
bool RelaunchProcess(const KilledProcess& target, DWORD* errorCode);

// Resolves the foreground window, applies every safety guard, then terminates
// the owning process and its children. With reopenAfterKill, and unless the app
// matches noReopenApps, the terminated executable is started again with the
// command line and working directory it had, or with no arguments when those
// cannot be read. Either way the captured target is returned so the tray can
// start it again later.
KillOutcome KillForegroundWindow(const std::vector<std::wstring>& protectedApps,
                                 const std::vector<std::wstring>& noReopenApps, bool reopenAfterKill);
