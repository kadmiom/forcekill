#pragma once

#include <windows.h>

#include <string>

namespace process_info {

// The full command line the process was started with, empty when it cannot be
// read (protected or another user's process, for example). Never throws.
std::wstring CommandLine(DWORD pid);

// The process's current working directory, empty when it cannot be read or does
// not look like a local path.
std::wstring WorkingDirectory(DWORD pid);

}  // namespace process_info
