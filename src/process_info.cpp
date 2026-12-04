#include "process_info.h"

#include <windows.h>
#include <winternl.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

// Process information classes Windows 8.1 and later answer for a process that
// only grants PROCESS_QUERY_LIMITED_INFORMATION.
constexpr ULONG kProcessBasicInformation = 0;
constexpr ULONG kProcessWow64Information = 26;
constexpr ULONG kProcessCommandLineInformation = 60;

constexpr LONG kStatusSuccess = 0;
constexpr LONG kStatusBufferOverflow = static_cast<LONG>(0x80000005);
constexpr LONG kStatusInfoLengthMismatch = static_cast<LONG>(0xC0000004);
constexpr LONG kStatusBufferTooSmall = static_cast<LONG>(0xC0000023);

// Offsets inside a target's PEB and RTL_USER_PROCESS_PARAMETERS. Both structures
// are internal, but these members sit at fixed positions for each architecture,
// and a wrong guess only costs us the working directory: the reader then falls
// back to the exe's own folder.
constexpr uintptr_t kPebParameters32 = 0x10;
constexpr uintptr_t kPebParameters64 = 0x20;
constexpr uintptr_t kParametersCurrentDirectory32 = 0x24;  // UNICODE_STRING DosPath
constexpr uintptr_t kParametersCurrentDirectory64 = 0x38;

using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);

NtQueryInformationProcessFn QueryFn() {
    static const NtQueryInformationProcessFn fn = []() -> NtQueryInformationProcessFn {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll)
            return nullptr;
        return reinterpret_cast<NtQueryInformationProcessFn>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationProcess")));
    }();
    return fn;
}

bool ReadRemote(HANDLE process, uintptr_t address, void* buffer, size_t size) {
    SIZE_T read = 0;
    return address != 0 &&
           ReadProcessMemory(process, reinterpret_cast<LPCVOID>(address), buffer, size, &read) != FALSE &&
           read == size;
}

// Reads a UNICODE_STRING that lives in the target process, together with the
// string it points at. wide selects the pointer size of the target.
bool ReadRemoteString(HANDLE process, uintptr_t address, bool wide, std::wstring* value) {
    USHORT length = 0;
    if (!ReadRemote(process, address, &length, sizeof(length)) || length == 0 ||
        length % sizeof(wchar_t) != 0)
        return false;

    uintptr_t stringAddress = 0;
    if (wide) {
        if (!ReadRemote(process, address + 8, &stringAddress, sizeof(stringAddress)))
            return false;
    } else {
        uint32_t narrow = 0;
        if (!ReadRemote(process, address + 4, &narrow, sizeof(narrow)))
            return false;
        stringAddress = narrow;
    }

    std::wstring text(length / sizeof(wchar_t), L'\0');
    if (!ReadRemote(process, stringAddress, text.data(), length))
        return false;
    value->assign(text.c_str());
    return !value->empty();
}

// A directory worth handing to CreateProcessW: a drive or UNC path, so a bad PEB
// read that happens to parse cannot turn into a bogus working directory.
bool LooksLikeLocalPath(const std::wstring& path) {
    if (path.size() >= 3 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/'))
        return true;
    return path.size() >= 3 && path[0] == L'\\' && path[1] == L'\\';
}

std::wstring ReadCommandLine(HANDLE process) {
    const NtQueryInformationProcessFn query = QueryFn();
    if (!query)
        return {};

    std::vector<BYTE> buffer(1024);
    for (int attempt = 0; attempt < 8; ++attempt) {
        ULONG needed = 0;
        const LONG status = query(process, kProcessCommandLineInformation, buffer.data(),
                                  static_cast<ULONG>(buffer.size()), &needed);
        if (status == kStatusInfoLengthMismatch || status == kStatusBufferTooSmall ||
            status == kStatusBufferOverflow) {
            const size_t size = needed > buffer.size() ? needed + 64 : buffer.size() * 2;
            if (size > 0x100000)
                return {};
            buffer.resize(size);
            continue;
        }
        if (status != kStatusSuccess)
            return {};

        const auto* value = reinterpret_cast<const UNICODE_STRING*>(buffer.data());
        if (value->Length == 0 || value->Length % sizeof(wchar_t) != 0)
            return {};

        // The kernel returns the string either behind the UNICODE_STRING header
        // in our own buffer or at a pointer into it; accept both layouts.
        const auto base = reinterpret_cast<uintptr_t>(buffer.data());
        const uintptr_t afterHeader = base + sizeof(UNICODE_STRING);
        const uintptr_t reported = reinterpret_cast<uintptr_t>(value->Buffer);
        uintptr_t data = 0;
        if (reported >= afterHeader && reported + value->Length <= base + buffer.size())
            data = reported;
        else if (afterHeader + value->Length <= base + buffer.size())
            data = afterHeader;
        if (data == 0)
            return {};

        std::wstring text(value->Length / sizeof(wchar_t), L'\0');
        std::memcpy(text.data(), reinterpret_cast<const void*>(data), value->Length);
        return text;
    }
    return {};
}

// Address of the target's RTL_USER_PROCESS_PARAMETERS, zero when unavailable.
uintptr_t ProcessParameters(HANDLE process, bool wow64) {
    const NtQueryInformationProcessFn query = QueryFn();
    if (!query)
        return 0;

    if (wow64) {
        // A 32-bit process under WOW64 keeps its own 32-bit PEB.
        ULONG_PTR peb32 = 0;
        if (query(process, kProcessWow64Information, &peb32, sizeof(peb32), nullptr) != kStatusSuccess ||
            peb32 == 0)
            return 0;
        uint32_t parameters = 0;
        if (!ReadRemote(process, static_cast<uintptr_t>(peb32) + kPebParameters32, &parameters,
                        sizeof(parameters)))
            return 0;
        return parameters;
    }

    PROCESS_BASIC_INFORMATION info{};
    ULONG returned = 0;
    if (query(process, kProcessBasicInformation, &info, sizeof(info), &returned) != kStatusSuccess ||
        !info.PebBaseAddress)
        return 0;
    uint64_t parameters = 0;
    if (!ReadRemote(process, reinterpret_cast<uintptr_t>(info.PebBaseAddress) + kPebParameters64,
                    &parameters, sizeof(parameters)))
        return 0;
    return static_cast<uintptr_t>(parameters);
}

std::wstring ReadWorkingDirectory(HANDLE process) {
    BOOL wow64 = FALSE;
    if (!IsWow64Process(process, &wow64))
        return {};

    const uintptr_t parameters = ProcessParameters(process, wow64 != FALSE);
    if (parameters == 0)
        return {};

    std::wstring directory;
    const bool read = wow64 ? ReadRemoteString(process, parameters + kParametersCurrentDirectory32, false, &directory)
                            : ReadRemoteString(process, parameters + kParametersCurrentDirectory64, true, &directory);
    if (!read || !LooksLikeLocalPath(directory))
        return {};
    return directory;
}

}  // namespace

std::wstring process_info::CommandLine(DWORD pid) {
    if (pid == 0)
        return {};

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return {};

    std::wstring value = ReadCommandLine(process);
    CloseHandle(process);
    return value;
}

std::wstring process_info::WorkingDirectory(DWORD pid) {
    if (pid == 0)
        return {};

    // The PEB is only reachable with VM read access, which is denied for a
    // process of another user or a higher integrity level.
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!process)
        return {};

    std::wstring value = ReadWorkingDirectory(process);
    CloseHandle(process);
    return value;
}
