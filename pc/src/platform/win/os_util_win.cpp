#include "platform/os_util.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <timeapi.h>

namespace qvdp {

bool BeginHighResTimer() { return timeBeginPeriod(1) == TIMERR_NOERROR; }

void EndHighResTimer() { timeEndPeriod(1); }

std::string LocalComputerName() {
    wchar_t name[256];
    DWORD length = static_cast<DWORD>(sizeof(name) / sizeof(name[0]));
    if (!GetComputerNameExW(ComputerNameDnsHostname, name, &length) || length == 0) {
        return std::string();
    }
    const int bytes =
        WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
        return std::string();
    }
    std::string utf8(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(length), utf8.data(), bytes, nullptr,
                        nullptr);
    return utf8;
}

uint8_t LocalOsKind() { return kOsKindWindows; }

}  // namespace qvdp
