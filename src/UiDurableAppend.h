#pragma once
#include <Windows.h>
#include <string>
// Caller owns the interprocess policy and any in-process journal mutex.
// False prevents the next side effect; bytes may nonetheless have been written.
inline bool UiDurableAppend(const std::wstring& path, const std::string& bytes) {
    if (path.empty() || bytes.empty() || bytes.size() > 65536) return false;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER zero{};
    const BOOL positioned = SetFilePointerEx(f, zero, nullptr, FILE_END);
    DWORD written = 0;
    const BOOL ok = positioned && WriteFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    const BOOL flushed = ok && written == bytes.size() ? FlushFileBuffers(f) : FALSE;
    const BOOL closed = CloseHandle(f);
    return ok && written == bytes.size() && flushed && closed;
}
