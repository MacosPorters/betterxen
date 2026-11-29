/*
 * The console type in the registry. A title can read the REG_DWORD ConsoleMode under
 * HKLM\Software\Microsoft\Windows NT\CurrentVersion\OEM instead of calling XSystemGetDeviceType
 * (target-build observation): it opens the key with RegOpenKeyW, reads the value with
 * RegQueryValueExW and maps 0x60 to Series S, 0x64 to Series X and 0x68 to the Scarlett devkit;
 * with no key it takes itself for a PC and sizes its memory for Series X. The XSystemDeviceType
 * numbers below are those of the authorized GDK (XboxScarlettLockhart 6, XboxScarlettAnaconda 7,
 * XboxScarlettDevkit 8, Pc 1). This test reads the value the same way and checks it against the
 * BetterXen profile (BX_PROFILE, as bx-cli run sets it) and against XSystemGetDeviceType.
 */
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" uint32_t WINAPI XSystemGetDeviceType();

namespace {

#define CHECK(condition)                                                                    \
    do {                                                                                    \
        if (!(condition)) {                                                                 \
            std::fprintf(stderr, "console mode:%d: %s\n", __LINE__, #condition);             \
            return 1;                                                                       \
        }                                                                                   \
    } while (false)

// The title's mapping of ConsoleMode to XSystemDeviceType, written out from the observation.
uint32_t device_type_for(DWORD mode) {
    switch (mode) {
        case 0x10: case 0x20: case 0x21: case 0x30: case 0x31: return 2;  // XboxOne
        case 0x40: return 3;                                              // XboxOneS
        case 0x50: return 4;                                              // XboxOneX
        case 0x58: return 5;                                              // XboxOneXDevkit
        case 0x60: return 6;                                              // XboxScarlettLockhart
        case 0x64: return 7;                                              // XboxScarlettAnaconda
        case 0x68: return 8;                                              // XboxScarlettDevkit
        default: return 0;                                                // Unknown
    }
}

}  // namespace

int main() {
    char profile[32] = {};
    GetEnvironmentVariableA("BX_PROFILE", profile, sizeof(profile));
    const bool anaconda = _stricmp(profile, "anaconda") == 0;
    const DWORD expected_mode = anaconda ? 0x64 : 0x60;

    HKEY key = nullptr;
    CHECK(RegOpenKeyW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM", &key) ==
          ERROR_SUCCESS);  // without it the title takes itself for a PC
    DWORD mode = 0;
    DWORD type = 0;
    DWORD size = sizeof(mode);
    const LSTATUS status = RegQueryValueExW(key, L"ConsoleMode", nullptr, &type, reinterpret_cast<BYTE*>(&mode), &size);
    RegCloseKey(key);
    CHECK(status == ERROR_SUCCESS);
    CHECK(type == REG_DWORD && size == sizeof(DWORD));
    std::printf("ConsoleMode=0x%lx profile=%s XSystemGetDeviceType=%u\n", static_cast<unsigned long>(mode),
                anaconda ? "anaconda" : "lockhart", XSystemGetDeviceType());
    CHECK(mode == expected_mode);
    CHECK(device_type_for(mode) == (anaconda ? 7u : 6u));
    CHECK(device_type_for(mode) == XSystemGetDeviceType());  // both ways of asking agree

    std::puts("PASS: test_console_mode");
    return 0;
}
