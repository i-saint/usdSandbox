#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <tlhelp32.h>
#include <psapi.h>

extern "C" {
#include <hidsdi.h>
#include <hidpi.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "hid.lib")

namespace {

constexpr USHORT kLogitechVid = 0x046D;
constexpr USHORT kUsagePageGenericDesktop = 0x01;
constexpr USHORT kUsageMouse = 0x02;
constexpr USHORT kUsageWheel = 0x38;
constexpr USHORT kUsagePageConsumer = 0x0C;
constexpr USHORT kUsageConsumerControl = 0x01;
constexpr USHORT kUsageAcPan = 0x0238;

constexpr UINT kTimerRedrawId = 1;

struct RawDeviceMeta {
    HANDLE handle = nullptr;
    DWORD type = 0;
    USHORT vendorId = 0;
    USHORT productId = 0;
    USHORT version = 0;
    USHORT usagePage = 0;
    USHORT usage = 0;
    DWORD mouseButtons = 0;
    bool mouseHasHWheel = false;
    std::wstring devicePath;
    std::wstring productName;
    std::vector<BYTE> preparsedData;
    bool hasWheel = false;
    bool hasAcPan = false;
};

struct EventStats {
    uint64_t wmMouseHWheel = 0;
    uint64_t wmMouseWheel = 0;
    uint64_t wmHScroll = 0;
    uint64_t wmVScroll = 0;
    uint64_t wmAppCommand = 0;
    uint64_t wmCustom = 0;
    uint64_t llMouseHWheel = 0;
    uint64_t llMouseWheel = 0;
    uint64_t llKeyboard = 0;
    uint64_t rawMouseHWheel = 0;
    uint64_t rawMouseWheel = 0;
    uint64_t rawHidLogitech = 0;
    uint64_t rawHidOther = 0;
    int lastHWheelDelta = 0;
    std::string lastSummary = "(waiting for input...)";
};

struct AppState {
    HWND mainWnd = nullptr;
    HWND childPlain = nullptr;
    HWND childNested = nullptr;
    HWND childHScroll = nullptr;

    HHOOK hMouseLL = nullptr;
    HHOOK hKeyboardLL = nullptr;
    HHOOK hGetMessage = nullptr;
    HHOOK hCallWndProc = nullptr;

    bool consumeWheelInChild = true;
    bool parentHasHScrollStyle = false;
    bool logRawMouseMove = false;
    bool verboseWindowMsgs = false;
    bool logKeyboardLL = true;
    bool logRawHid = true;
    bool dirtyUi = true;

    std::chrono::steady_clock::time_point startTime = std::chrono::steady_clock::now();
    std::map<HANDLE, RawDeviceMeta> rawDevices;
    EventStats stats;
    std::deque<std::string> recentLogs;
};

AppState g_app;

double ElapsedMs()
{
    auto now = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(now - g_app.startTime).count();
}

std::string WideToUtf8(const std::wstring& w)
{
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string FormatHwndTag(HWND hwnd)
{
    if (!hwnd) return "NULL";
    if (hwnd == g_app.mainWnd) return "Main_Parent";
    if (hwnd == g_app.childPlain) return "Child_Plain";
    if (hwnd == g_app.childNested) return "Child_Nested";
    if (hwnd == g_app.childHScroll) return "Child_HScroll";

    wchar_t cls[128] = {};
    GetClassNameW(hwnd, cls, _countof(cls));
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);

    std::ostringstream oss;
    oss << "HWND(0x" << std::hex << reinterpret_cast<uintptr_t>(hwnd) << std::dec
        << " cls=\"" << WideToUtf8(cls) << "\"";
    if (pid != GetCurrentProcessId()) {
        oss << " extPid=" << pid;
    }
    oss << ")";
    return oss.str();
}

std::string MessageName(UINT msg)
{
    switch (msg) {
    case WM_MOUSEWHEEL: return "WM_MOUSEWHEEL";
    case WM_MOUSEHWHEEL: return "WM_MOUSEHWHEEL";
    case WM_HSCROLL: return "WM_HSCROLL";
    case WM_VSCROLL: return "WM_VSCROLL";
    case WM_APPCOMMAND: return "WM_APPCOMMAND";
    case WM_COMMAND: return "WM_COMMAND";
    case WM_INPUT: return "WM_INPUT";
    case WM_INPUT_DEVICE_CHANGE: return "WM_INPUT_DEVICE_CHANGE";
    case WM_GESTURE: return "WM_GESTURE";
    case WM_GESTURENOTIFY: return "WM_GESTURENOTIFY";
    case WM_POINTERWHEEL: return "WM_POINTERWHEEL";
    case WM_POINTERHWHEEL: return "WM_POINTERHWHEEL";
    case WM_POINTERUPDATE: return "WM_POINTERUPDATE";
    case WM_POINTERDOWN: return "WM_POINTERDOWN";
    case WM_POINTERUP: return "WM_POINTERUP";
    case WM_XBUTTONDOWN: return "WM_XBUTTONDOWN";
    case WM_XBUTTONUP: return "WM_XBUTTONUP";
    case WM_XBUTTONDBLCLK: return "WM_XBUTTONDBLCLK";
    case WM_MBUTTONDOWN: return "WM_MBUTTONDOWN";
    case WM_MBUTTONUP: return "WM_MBUTTONUP";
    case WM_LBUTTONDOWN: return "WM_LBUTTONDOWN";
    case WM_LBUTTONUP: return "WM_LBUTTONUP";
    case WM_RBUTTONDOWN: return "WM_RBUTTONDOWN";
    case WM_RBUTTONUP: return "WM_RBUTTONUP";
    case WM_KEYDOWN: return "WM_KEYDOWN";
    case WM_KEYUP: return "WM_KEYUP";
    case WM_SYSKEYDOWN: return "WM_SYSKEYDOWN";
    case WM_SYSKEYUP: return "WM_SYSKEYUP";
    case WM_CHAR: return "WM_CHAR";
    case WM_PARENTNOTIFY: return "WM_PARENTNOTIFY";
    case WM_NOTIFY: return "WM_NOTIFY";
    case WM_ACTIVATE: return "WM_ACTIVATE";
    case WM_SETFOCUS: return "WM_SETFOCUS";
    case WM_KILLFOCUS: return "WM_KILLFOCUS";
    case WM_MOUSEMOVE: return "WM_MOUSEMOVE";
    case WM_NCMOUSEMOVE: return "WM_NCMOUSEMOVE";
    case WM_NCHITTEST: return "WM_NCHITTEST";
    case WM_SETCURSOR: return "WM_SETCURSOR";
    default: break;
    }

    if (msg >= 0xC000 && msg <= 0xFFFF) {
        wchar_t regName[256] = {};
        if (GetClipboardFormatNameW(msg, regName, _countof(regName)) > 0) {
            std::ostringstream oss;
            oss << "REGISTERED(0x" << std::hex << msg << ":\"" << WideToUtf8(regName) << "\")";
            return oss.str();
        }
        std::ostringstream oss;
        oss << "REGISTERED(0x" << std::hex << msg << ")";
        return oss.str();
    }
    if (msg >= WM_APP && msg < 0xC000) {
        std::ostringstream oss;
        oss << "WM_APP+" << (msg - WM_APP) << "(0x" << std::hex << msg << ")";
        return oss.str();
    }
    if (msg >= WM_USER && msg < WM_APP) {
        std::ostringstream oss;
        oss << "WM_USER+" << (msg - WM_USER) << "(0x" << std::hex << msg << ")";
        return oss.str();
    }

    std::ostringstream oss;
    oss << "MSG(0x" << std::hex << msg << ")";
    return oss.str();
}

const char* ScrollCodeName(WORD code)
{
    switch (code) {
    case SB_LINELEFT: return "SB_LINELEFT/UP";
    case SB_LINERIGHT: return "SB_LINERIGHT/DOWN";
    case SB_PAGELEFT: return "SB_PAGELEFT/UP";
    case SB_PAGERIGHT: return "SB_PAGERIGHT/DOWN";
    case SB_THUMBPOSITION: return "SB_THUMBPOSITION";
    case SB_THUMBTRACK: return "SB_THUMBTRACK";
    case SB_LEFT: return "SB_LEFT/TOP";
    case SB_RIGHT: return "SB_RIGHT/BOTTOM";
    case SB_ENDSCROLL: return "SB_ENDSCROLL";
    default: return "SB_UNKNOWN";
    }
}

bool IsInterestingWindowMessage(UINT msg)
{
    if (g_app.verboseWindowMsgs) {
        return msg != WM_PAINT && msg != WM_NCPAINT && msg != WM_ERASEBKGND && msg != WM_TIMER && msg != WM_INPUT;
    }

    if (msg == WM_MOUSEHWHEEL || msg == WM_MOUSEWHEEL ||
        msg == WM_HSCROLL || msg == WM_VSCROLL ||
        msg == WM_APPCOMMAND || msg == WM_GESTURE ||
        msg == WM_POINTERWHEEL || msg == WM_POINTERHWHEEL ||
        msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP ||
        msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) {
        return true;
    }

    // Always surface custom / registered messages (0x0400..0xFFFF) so vendor messages never hide.
    if (msg >= WM_USER) {
        return true;
    }
    return false;
}

void PushLog(const std::string& line, bool showInUi = true)
{
    std::ostringstream oss;
    oss << "[" << std::fixed << std::setprecision(1) << std::setw(9) << ElapsedMs() << "ms] " << line;
    const std::string formatted = oss.str();
    std::printf("%s\n", formatted.c_str());
    std::fflush(stdout);

    if (showInUi) {
        g_app.stats.lastSummary = formatted;
        g_app.recentLogs.push_back(formatted);
        while (g_app.recentLogs.size() > 14) {
            g_app.recentLogs.pop_front();
        }
        g_app.dirtyUi = true;
    }
}

std::string FormatWindowContext()
{
    POINT pt{};
    GetCursorPos(&pt);
    HWND underCursor = WindowFromPoint(pt);
    HWND focused = GetFocus();
    HWND fg = GetForegroundWindow();

    std::ostringstream oss;
    oss << "cursor=(" << pt.x << "," << pt.y << ") under=" << FormatHwndTag(underCursor)
        << " focus=" << FormatHwndTag(focused)
        << " fg=" << FormatHwndTag(fg);
    return oss.str();
}

std::string FormatMsgDetails(UINT msg, WPARAM wParam, LPARAM lParam)
{
    std::ostringstream oss;
    oss << MessageName(msg) << " wParam=0x" << std::hex << wParam << " lParam=0x" << lParam << std::dec;

    if (msg == WM_MOUSEHWHEEL || msg == WM_MOUSEWHEEL) {
        short delta = GET_WHEEL_DELTA_WPARAM(wParam);
        WORD keys = GET_KEYSTATE_WPARAM(wParam);
        int x = GET_X_LPARAM(lParam);
        int y = GET_Y_LPARAM(lParam);
        oss << " [delta=" << delta << " keys=0x" << std::hex << keys << std::dec
            << " screen=(" << x << "," << y << ")]";
    } else if (msg == WM_HSCROLL || msg == WM_VSCROLL) {
        WORD code = LOWORD(wParam);
        WORD pos = HIWORD(wParam);
        HWND ctl = reinterpret_cast<HWND>(lParam);
        oss << " [code=" << ScrollCodeName(code) << "(" << code << ") pos=" << pos
            << " ctl=" << FormatHwndTag(ctl) << "]";
    } else if (msg == WM_APPCOMMAND) {
        UINT cmd = GET_APPCOMMAND_LPARAM(lParam);
        UINT dev = GET_DEVICE_LPARAM(lParam);
        oss << " [appCmd=" << cmd << " dev=0x" << std::hex << dev << std::dec << "]";
    }
    return oss.str();
}

bool IsProcessElevated()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    bool elevated = false;
    if (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size)) {
        elevated = (elevation.TokenIsElevated != 0);
    }
    CloseHandle(token);
    return elevated;
}

void PrintRunningLogitechProcesses()
{
    std::printf("=== Logitech / Input Helper Processes ===\n");
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        std::printf("  (failed to snapshot processes)\n");
        return;
    }

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    int found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring name = pe.szExeFile;
            std::wstring lower = name;
            std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
            if (lower.find(L"logi") != std::wstring::npos ||
                lower.find(L"lghub") != std::wstring::npos ||
                lower.find(L"setpoint") != std::wstring::npos ||
                lower.find(L"xmouse") != std::wstring::npos ||
                lower.find(L"autohotkey") != std::wstring::npos) {
                std::printf("  PID=%-6lu  %s\n", pe.th32ProcessID, WideToUtf8(name).c_str());
                ++found;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);

    if (found == 0) {
        std::printf("  (no Logitech / mouse remapper process detected)\n");
    }
}

void QueryHidProductAndCaps(RawDeviceMeta& meta)
{
    if (!meta.devicePath.empty()) {
        HANDLE hFile = CreateFileW(
            meta.devicePath.c_str(),
            0,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            wchar_t prod[256] = {};
            if (HidD_GetProductString(hFile, prod, sizeof(prod))) {
                meta.productName = prod;
            }
            CloseHandle(hFile);
        }
    }

    UINT preparsedSize = 0;
    if (GetRawInputDeviceInfoW(meta.handle, RIDI_PREPARSEDDATA, nullptr, &preparsedSize) == 0 && preparsedSize > 0) {
        meta.preparsedData.resize(preparsedSize);
        if (GetRawInputDeviceInfoW(meta.handle, RIDI_PREPARSEDDATA, meta.preparsedData.data(), &preparsedSize) != static_cast<UINT>(-1)) {
            PHIDP_PREPARSED_DATA ppd = reinterpret_cast<PHIDP_PREPARSED_DATA>(meta.preparsedData.data());
            HIDP_CAPS caps{};
            if (HidP_GetCaps(ppd, &caps) == HIDP_STATUS_SUCCESS && caps.NumberInputValueCaps > 0) {
                USHORT numValCaps = caps.NumberInputValueCaps;
                std::vector<HIDP_VALUE_CAPS> valCaps(numValCaps);
                if (HidP_GetValueCaps(HidP_Input, valCaps.data(), &numValCaps, ppd) == HIDP_STATUS_SUCCESS) {
                    for (USHORT i = 0; i < numValCaps; ++i) {
                        const auto& vc = valCaps[i];
                        auto hasUsage = [&](USHORT page, USHORT usage) {
                            if (vc.UsagePage != page) return false;
                            if (vc.IsRange) {
                                return usage >= vc.Range.UsageMin && usage <= vc.Range.UsageMax;
                            }
                            return vc.NotRange.Usage == usage;
                        };
                        if (hasUsage(kUsagePageGenericDesktop, kUsageWheel)) {
                            meta.hasWheel = true;
                        }
                        if (hasUsage(kUsagePageConsumer, kUsageAcPan)) {
                            meta.hasAcPan = true;
                        }
                    }
                }
            }
        } else {
            meta.preparsedData.clear();
        }
    }
}

void EnumerateAndRegisterRawInput(HWND targetHwnd)
{
    UINT numDevices = 0;
    if (GetRawInputDeviceList(nullptr, &numDevices, sizeof(RAWINPUTDEVICELIST)) != 0 || numDevices == 0) {
        std::printf("GetRawInputDeviceList failed or returned 0 devices.\n");
        return;
    }

    std::vector<RAWINPUTDEVICELIST> list(numDevices);
    if (GetRawInputDeviceList(list.data(), &numDevices, sizeof(RAWINPUTDEVICELIST)) == static_cast<UINT>(-1)) {
        std::printf("GetRawInputDeviceList read failed.\n");
        return;
    }

    std::printf("\n=== Raw Input Devices (Mouse / HID) ===\n");
    std::set<std::pair<USHORT, USHORT>> collectionsToSubscribe;
    collectionsToSubscribe.insert({ kUsagePageGenericDesktop, kUsageMouse });
    collectionsToSubscribe.insert({ kUsagePageConsumer, kUsageConsumerControl });

    for (const auto& dev : list) {
        if (dev.dwType != RIM_TYPEMOUSE && dev.dwType != RIM_TYPEHID) {
            continue;
        }

        RawDeviceMeta meta;
        meta.handle = dev.hDevice;
        meta.type = dev.dwType;

        RID_DEVICE_INFO info{};
        info.cbSize = sizeof(info);
        UINT infoSize = sizeof(info);
        if (GetRawInputDeviceInfoW(dev.hDevice, RIDI_DEVICEINFO, &info, &infoSize) != static_cast<UINT>(-1)) {
            if (info.dwType == RIM_TYPEHID) {
                meta.vendorId = static_cast<USHORT>(info.hid.dwVendorId);
                meta.productId = static_cast<USHORT>(info.hid.dwProductId);
                meta.version = static_cast<USHORT>(info.hid.dwVersionNumber);
                meta.usagePage = info.hid.usUsagePage;
                meta.usage = info.hid.usUsage;
            } else if (info.dwType == RIM_TYPEMOUSE) {
                meta.mouseButtons = info.mouse.dwNumberOfButtons;
                meta.mouseHasHWheel = (info.mouse.fHasHorizontalWheel != FALSE);
            }
        }

        UINT nameLen = 0;
        if (GetRawInputDeviceInfoW(dev.hDevice, RIDI_DEVICENAME, nullptr, &nameLen) == 0 && nameLen > 0) {
            std::wstring name(nameLen, L'\0');
            if (GetRawInputDeviceInfoW(dev.hDevice, RIDI_DEVICENAME, name.data(), &nameLen) != static_cast<UINT>(-1)) {
                while (!name.empty() && name.back() == L'\0') name.pop_back();
                meta.devicePath = std::move(name);
            }
        }

        if (dev.dwType == RIM_TYPEHID) {
            QueryHidProductAndCaps(meta);
        }

        const bool isLogitech = (meta.vendorId == kLogitechVid) ||
            (meta.devicePath.find(L"VID_046D") != std::wstring::npos) ||
            (meta.devicePath.find(L"vid_046d") != std::wstring::npos) ||
            (meta.devicePath.find(L"VID&0002046D") != std::wstring::npos);

        const bool isVendorPage = (meta.usagePage >= 0xFF00);

        if (dev.dwType == RIM_TYPEHID && (isLogitech || isVendorPage || meta.hasAcPan || meta.hasWheel)) {
            collectionsToSubscribe.insert({ meta.usagePage, meta.usage });
        }

        if (dev.dwType == RIM_TYPEMOUSE) {
            std::printf("  [MOUSE]%s buttons=%lu hasHWheel=%s path=\"%s\"\n",
                (isLogitech ? " [LOGITECH]" : ""),
                meta.mouseButtons,
                (meta.mouseHasHWheel ? "YES" : "NO"),
                WideToUtf8(meta.devicePath).c_str());
        } else {
            std::printf("  [HID  ]%s VID:PID=%04X:%04X UsagePage:Usage=%04X:%04X%s%s",
                (isLogitech ? " [LOGITECH]" : ""),
                meta.vendorId, meta.productId,
                meta.usagePage, meta.usage,
                (meta.hasWheel ? " [Wheel]" : ""),
                (meta.hasAcPan ? " [AC_Pan]" : ""));
            if (!meta.productName.empty()) {
                std::printf(" Product=\"%s\"", WideToUtf8(meta.productName).c_str());
            }
            std::printf("\n");
        }

        g_app.rawDevices[dev.hDevice] = std::move(meta);
    }

    std::printf("\n=== RegisterRawInputDevices (RIDEV_INPUTSINK) ===\n");
    for (const auto& [page, usage] : collectionsToSubscribe) {
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = page;
        rid.usUsage = usage;
        rid.dwFlags = RIDEV_INPUTSINK;
        rid.hwndTarget = targetHwnd;

        if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
            std::printf("  OK   UsagePage=0x%04X Usage=0x%04X\n", page, usage);
        } else {
            DWORD err = GetLastError();
            std::printf("  FAIL UsagePage=0x%04X Usage=0x%04X (err=%lu)\n", page, usage, err);
        }
    }
    std::fflush(stdout);
}

void HandleRawInput(HRAWINPUT hRawInput)
{
    UINT size = 0;
    if (GetRawInputData(hRawInput, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0) {
        return;
    }

    std::vector<BYTE> buffer(size);
    if (GetRawInputData(hRawInput, RID_INPUT, buffer.data(), &size, sizeof(RAWINPUTHEADER)) != size) {
        return;
    }

    const RAWINPUT* raw = reinterpret_cast<const RAWINPUT*>(buffer.data());
    auto it = g_app.rawDevices.find(raw->header.hDevice);

    if (raw->header.dwType == RIM_TYPEMOUSE) {
        const RAWMOUSE& m = raw->data.mouse;
        const bool hasHWheel = (m.usButtonFlags & RI_MOUSE_HWHEEL) != 0;
        const bool hasWheel = (m.usButtonFlags & RI_MOUSE_WHEEL) != 0;
        const bool hasOtherButtons = (m.usButtonFlags & ~(RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL)) != 0;

        if (!hasHWheel && !hasWheel && !hasOtherButtons && !g_app.logRawMouseMove) {
            return;
        }

        std::ostringstream oss;
        oss << "[RAW_MOUSE] dev=0x" << std::hex << reinterpret_cast<uintptr_t>(raw->header.hDevice)
            << " flags=0x" << m.usFlags
            << " btnFlags=0x" << m.usButtonFlags
            << " btnData=0x" << m.usButtonData << std::dec;

        if (hasHWheel) {
            short delta = static_cast<short>(m.usButtonData);
            g_app.stats.rawMouseHWheel++;
            g_app.stats.lastHWheelDelta = delta;
            oss << " *** RI_MOUSE_HWHEEL delta=" << delta << " ***";
        }
        if (hasWheel) {
            short delta = static_cast<short>(m.usButtonData);
            g_app.stats.rawMouseWheel++;
            oss << " *** RI_MOUSE_WHEEL delta=" << delta << " ***";
        }
        if (m.lLastX != 0 || m.lLastY != 0) {
            oss << " dxy=(" << m.lLastX << "," << m.lLastY << ")";
        }
        if (m.ulExtraInformation != 0) {
            oss << " extra=0x" << std::hex << m.ulExtraInformation << std::dec;
        }

        PushLog(oss.str(), hasHWheel || hasWheel || hasOtherButtons);
    } else if (raw->header.dwType == RIM_TYPEHID) {
        if (!g_app.logRawHid) {
            return;
        }

        const RAWHID& h = raw->data.hid;
        bool isLogitech = false;
        USHORT page = 0;
        USHORT usage = 0;
        USHORT vid = 0;
        USHORT pid = 0;
        PHIDP_PREPARSED_DATA ppd = nullptr;

        if (it != g_app.rawDevices.end()) {
            const RawDeviceMeta& meta = it->second;
            vid = meta.vendorId;
            pid = meta.productId;
            page = meta.usagePage;
            usage = meta.usage;
            isLogitech = (vid == kLogitechVid);
            if (!meta.preparsedData.empty()) {
                ppd = reinterpret_cast<PHIDP_PREPARSED_DATA>(const_cast<BYTE*>(meta.preparsedData.data()));
            }
        }

        if (isLogitech) {
            g_app.stats.rawHidLogitech++;
        } else {
            g_app.stats.rawHidOther++;
        }

        for (DWORD idx = 0; idx < h.dwCount; ++idx) {
            const BYTE* report = h.bRawData + (idx * h.dwSizeHid);
            std::ostringstream oss;
            oss << "[RAW_HID" << (isLogitech ? ":LOGITECH" : "") << "] "
                << std::hex << std::uppercase << std::setfill('0')
                << "VID:PID=" << std::setw(4) << vid << ":" << std::setw(4) << pid
                << " UP:U=" << std::setw(4) << page << ":" << std::setw(4) << usage
                << std::dec << " len=" << h.dwSizeHid << " bytes=[";

            const DWORD dumpLen = std::min<DWORD>(h.dwSizeHid, 32);
            for (DWORD b = 0; b < dumpLen; ++b) {
                if (b > 0) oss << ' ';
                oss << std::hex << std::uppercase << std::setw(2) << std::setfill('0') << static_cast<int>(report[b]);
            }
            if (h.dwSizeHid > dumpLen) {
                oss << " ...";
            }
            oss << "]" << std::dec;

            // Decode Logitech HID++ 1.0/2.0 short (0x10), long (0x11), very-long (0x12) headers.
            if (isLogitech && h.dwSizeHid >= 4 && (report[0] == 0x10 || report[0] == 0x11 || report[0] == 0x12)) {
                BYTE reportId = report[0];
                BYTE devIdx = report[1];
                BYTE featIdx = report[2];
                BYTE funcSw = report[3];
                oss << " {HID++ rep=0x" << std::hex << static_cast<int>(reportId)
                    << " devIdx=0x" << static_cast<int>(devIdx)
                    << " feat/sub=0x" << static_cast<int>(featIdx)
                    << " fn=" << ((funcSw >> 4) & 0x0F)
                    << " sw=" << (funcSw & 0x0F) << std::dec << "}";
            }

            // Try extracting standard AC Pan (0x0C/0x0238) or Wheel (0x01/0x38) value if preparsed data is available.
            if (ppd != nullptr) {
                LONG scaledPan = 0;
                if (HidP_GetScaledUsageValue(
                        HidP_Input,
                        kUsagePageConsumer,
                        0,
                        kUsageAcPan,
                        &scaledPan,
                        ppd,
                        reinterpret_cast<PCHAR>(const_cast<BYTE*>(report)),
                        h.dwSizeHid) == HIDP_STATUS_SUCCESS && scaledPan != 0) {
                    oss << " *** HID_AC_PAN=" << scaledPan << " ***";
                }
                LONG scaledWheel = 0;
                if (HidP_GetScaledUsageValue(
                        HidP_Input,
                        kUsagePageGenericDesktop,
                        0,
                        kUsageWheel,
                        &scaledWheel,
                        ppd,
                        reinterpret_cast<PCHAR>(const_cast<BYTE*>(report)),
                        h.dwSizeHid) == HIDP_STATUS_SUCCESS && scaledWheel != 0) {
                    oss << " *** HID_WHEEL=" << scaledWheel << " ***";
                }
            }

            PushLog(oss.str());
        }
    }
}

LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION && lParam != 0) {
        const UINT msg = static_cast<UINT>(wParam);
        const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);

        if (msg == WM_MOUSEHWHEEL || msg == WM_MOUSEWHEEL ||
            msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP ||
            msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) {
            short delta = static_cast<short>(HIWORD(info->mouseData));
            const bool injected = (info->flags & LLMHF_INJECTED) != 0;
            const bool lowerIl = (info->flags & LLMHF_LOWER_IL_INJECTED) != 0;

            if (msg == WM_MOUSEHWHEEL) {
                g_app.stats.llMouseHWheel++;
                g_app.stats.lastHWheelDelta = delta;
            } else if (msg == WM_MOUSEWHEEL) {
                g_app.stats.llMouseWheel++;
            }

            HWND under = WindowFromPoint(info->pt);
            std::ostringstream oss;
            oss << "[WH_MOUSE_LL] " << MessageName(msg)
                << " delta/hiword=" << delta
                << " pt=(" << info->pt.x << "," << info->pt.y << ")"
                << " injected=" << (injected ? "YES" : "NO")
                << (lowerIl ? "(LOWER_IL)" : "")
                << " extra=0x" << std::hex << info->dwExtraInfo << std::dec
                << " under=" << FormatHwndTag(under);
            PushLog(oss.str());
        }
    }
    return CallNextHookEx(g_app.hMouseLL, nCode, wParam, lParam);
}

LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION && lParam != 0 && g_app.logKeyboardLL) {
        const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const bool injected = (info->flags & LLKHF_INJECTED) != 0;
        const UINT msg = static_cast<UINT>(wParam);

        // Log injected key events unconditionally (e.g. Logi Options+ remapped thumb wheel to shortcut),
        // and non-injected keydowns so modifier combos like Shift+Wheel are visible too.
        if (injected || msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
            g_app.stats.llKeyboard++;
            std::ostringstream oss;
            oss << "[WH_KEYBOARD_LL] " << MessageName(msg)
                << " vk=0x" << std::hex << info->vkCode
                << " scan=0x" << info->scanCode << std::dec
                << " injected=" << (injected ? "YES" : "NO")
                << " extra=0x" << std::hex << info->dwExtraInfo << std::dec;
            PushLog(oss.str(), injected);
        }
    }
    return CallNextHookEx(g_app.hKeyboardLL, nCode, wParam, lParam);
}

LRESULT CALLBACK GetMsgHookProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION && wParam == PM_REMOVE && lParam != 0) {
        const MSG* m = reinterpret_cast<const MSG*>(lParam);
        if (IsInterestingWindowMessage(m->message)) {
            std::ostringstream oss;
            oss << "[GETMSG/Posted] target=" << FormatHwndTag(m->hwnd) << " "
                << FormatMsgDetails(m->message, m->wParam, m->lParam)
                << " | " << FormatWindowContext();
            PushLog(oss.str());
        }
    }
    return CallNextHookEx(g_app.hGetMessage, nCode, wParam, lParam);
}

LRESULT CALLBACK CallWndHookProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION && lParam != 0) {
        const CWPSTRUCT* cwp = reinterpret_cast<const CWPSTRUCT*>(lParam);
        if (IsInterestingWindowMessage(cwp->message)) {
            std::ostringstream oss;
            oss << "[CALLWND/Sent" << (wParam ? ":sameThread" : ":crossThread") << "] target="
                << FormatHwndTag(cwp->hwnd) << " "
                << FormatMsgDetails(cwp->message, cwp->wParam, cwp->lParam)
                << " | " << FormatWindowContext();
            PushLog(oss.str());
        }
    }
    return CallNextHookEx(g_app.hCallWndProc, nCode, wParam, lParam);
}

void RecordWndProcStats(UINT msg, WPARAM wParam)
{
    switch (msg) {
    case WM_MOUSEHWHEEL:
        g_app.stats.wmMouseHWheel++;
        g_app.stats.lastHWheelDelta = GET_WHEEL_DELTA_WPARAM(wParam);
        break;
    case WM_MOUSEWHEEL:
        g_app.stats.wmMouseWheel++;
        break;
    case WM_HSCROLL:
        g_app.stats.wmHScroll++;
        break;
    case WM_VSCROLL:
        g_app.stats.wmVScroll++;
        break;
    case WM_APPCOMMAND:
        g_app.stats.wmAppCommand++;
        break;
    default:
        if (msg >= WM_USER) {
            g_app.stats.wmCustom++;
        }
        break;
    }
}

void ToggleParentHScrollStyle()
{
    g_app.parentHasHScrollStyle = !g_app.parentHasHScrollStyle;
    LONG_PTR style = GetWindowLongPtrW(g_app.mainWnd, GWL_STYLE);
    if (g_app.parentHasHScrollStyle) {
        style |= WS_HSCROLL;
    } else {
        style &= ~WS_HSCROLL;
    }
    SetWindowLongPtrW(g_app.mainWnd, GWL_STYLE, style);
    if (g_app.parentHasHScrollStyle) {
        SCROLLINFO si{};
        si.cbSize = sizeof(si);
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        si.nMin = 0;
        si.nMax = 1000;
        si.nPage = 100;
        si.nPos = 500;
        SetScrollInfo(g_app.mainWnd, SB_HORZ, &si, TRUE);
    }
    SetWindowPos(g_app.mainWnd, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    PushLog(std::string("[TOGGLE] Main_Parent WS_HSCROLL = ") + (g_app.parentHasHScrollStyle ? "ON" : "OFF"));
}

void DrawBoxWindow(HWND hwnd, const wchar_t* title, const wchar_t* subtitle, COLORREF bgColor)
{
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);

    RECT rc{};
    GetClientRect(hwnd, &rc);

    HBRUSH bg = CreateSolidBrush(bgColor);
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    const bool isFocused = (GetFocus() == hwnd);
    HPEN pen = CreatePen(PS_SOLID, isFocused ? 4 : 1, isFocused ? RGB(30, 110, 230) : RGB(120, 120, 120));
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    Rectangle(hdc, rc.left + 1, rc.top + 1, rc.right - 1, rc.bottom - 1);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(20, 20, 20));
    RECT textRc = rc;
    InflateRect(&textRc, -10, -8);

    wchar_t header[256] = {};
    swprintf_s(header, L"%s\nHWND=0x%p%s\n%s",
        title,
        static_cast<void*>(hwnd),
        isFocused ? L"  [FOCUSED]" : L"",
        subtitle);
    DrawTextW(hdc, header, -1, &textRc, DT_LEFT | DT_TOP | DT_WORDBREAK);

    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK ChildWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (IsInterestingWindowMessage(msg)) {
        RecordWndProcStats(msg, wParam);
        std::ostringstream oss;
        oss << "[WNDPROC] " << FormatHwndTag(hwnd) << " "
            << FormatMsgDetails(msg, wParam, lParam)
            << (g_app.consumeWheelInChild ? " (consume=return 0)" : " (pass to DefWindowProc)");
        PushLog(oss.str());
    }

    switch (msg) {
    case WM_LBUTTONDOWN:
        SetFocus(hwnd);
        g_app.dirtyUi = true;
        return 0;

    case WM_KEYDOWN:
        return SendMessageW(g_app.mainWnd, msg, wParam, lParam);

    case WM_MOUSEHWHEEL:
    case WM_MOUSEWHEEL:
        if (g_app.consumeWheelInChild) {
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_HSCROLL:
    case WM_VSCROLL:
        if (hwnd == g_app.childHScroll) {
            int bar = (msg == WM_HSCROLL) ? SB_HORZ : SB_VERT;
            SCROLLINFO si{};
            si.cbSize = sizeof(si);
            si.fMask = SIF_ALL;
            GetScrollInfo(hwnd, bar, &si);
            switch (LOWORD(wParam)) {
            case SB_LINELEFT: si.nPos -= 20; break;
            case SB_LINERIGHT: si.nPos += 20; break;
            case SB_PAGELEFT: si.nPos -= static_cast<int>(si.nPage); break;
            case SB_PAGERIGHT: si.nPos += static_cast<int>(si.nPage); break;
            case SB_THUMBTRACK: si.nPos = si.nTrackPos; break;
            default: break;
            }
            si.fMask = SIF_POS;
            SetScrollInfo(hwnd, bar, &si, TRUE);
        }
        if (g_app.consumeWheelInChild) {
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_PAINT:
        if (hwnd == g_app.childPlain) {
            DrawBoxWindow(hwnd, L"Child_Plain (No Scroll Style)",
                L"Hover & spin 2nd wheel here.\nClick to focus.", RGB(235, 243, 252));
        } else if (hwnd == g_app.childNested) {
            DrawBoxWindow(hwnd, L"Child_Nested (Grandchild)",
                L"Nested inside Child_Plain.\nTests child -> parent bubbling.", RGB(220, 232, 248));
        } else if (hwnd == g_app.childHScroll) {
            DrawBoxWindow(hwnd, L"Child_HScroll (WS_HSCROLL | WS_VSCROLL)",
                L"Has real scrollbars.\nTests if Logi Options+ switches\nWM_MOUSEHWHEEL <-> WM_HSCROLL.",
                RGB(232, 248, 236));
        }
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void PaintMainWindow(HWND hwnd)
{
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);

    RECT rc{};
    GetClientRect(hwnd, &rc);

    HBRUSH bg = CreateSolidBrush(RGB(246, 246, 246));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(20, 20, 20));

    HFONT font = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        FIXED_PITCH | FF_MODERN, L"Consolas");
    HGDIOBJ oldFont = SelectObject(hdc, font);

    std::wostringstream wss;
    wss << L"Mouse 2nd Wheel / Logitech MX Master Diagnostic   (Hover any zone & spin thumb wheel)\n"
        << L"[H] Child Consume=" << (g_app.consumeWheelInChild ? L"ON(return 0)" : L"OFF(DefWindowProc)")
        << L"  [S] Parent WS_HSCROLL=" << (g_app.parentHasHScrollStyle ? L"ON" : L"OFF")
        << L"  [I] RawHID=" << (g_app.logRawHid ? L"ON" : L"OFF")
        << L"  [K] KeyLL=" << (g_app.logKeyboardLL ? L"ON" : L"OFF")
        << L"  [M] RawMove=" << (g_app.logRawMouseMove ? L"ON" : L"OFF")
        << L"  [V] Verbose=" << (g_app.verboseWindowMsgs ? L"ON" : L"OFF")
        << L"  [C] Clear  [ESC] Quit\n"
        << L"---------------------------------------------------------------------------------------------------\n"
        << L"WndProc:  HWHEEL=" << g_app.stats.wmMouseHWheel
        << L"  WHEEL=" << g_app.stats.wmMouseWheel
        << L"  HSCROLL=" << g_app.stats.wmHScroll
        << L"  VSCROLL=" << g_app.stats.wmVScroll
        << L"  APPCOMMAND=" << g_app.stats.wmAppCommand
        << L"  CUSTOM=" << g_app.stats.wmCustom
        << L"  LastDelta=" << g_app.stats.lastHWheelDelta << L"\n"
        << L"LL Hook:  HWHEEL=" << g_app.stats.llMouseHWheel
        << L"  WHEEL=" << g_app.stats.llMouseWheel
        << L"  KEY_EVENTS=" << g_app.stats.llKeyboard << L"\n"
        << L"RawInput: MOUSE_HWHEEL=" << g_app.stats.rawMouseHWheel
        << L"  MOUSE_WHEEL=" << g_app.stats.rawMouseWheel
        << L"  HID_LOGITECH=" << g_app.stats.rawHidLogitech
        << L"  HID_OTHER=" << g_app.stats.rawHidOther << L"\n";

    RECT topRc{ 12, 10, rc.right - 12, 130 };
    std::wstring topStr = wss.str();
    DrawTextW(hdc, topStr.c_str(), -1, &topRc, DT_LEFT | DT_TOP);

    // Label the right-hand parent-only drop zone.
    RECT parentZone{ 650, 140, rc.right - 16, 360 };
    const bool parentFocused = (GetFocus() == hwnd);
    HPEN pen = CreatePen(PS_SOLID, parentFocused ? 4 : 1, parentFocused ? RGB(30, 110, 230) : RGB(150, 140, 120));
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    HBRUSH zoneBrush = CreateSolidBrush(RGB(252, 245, 232));
    FillRect(hdc, &parentZone, zoneBrush);
    DeleteObject(zoneBrush);
    HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    Rectangle(hdc, parentZone.left, parentZone.top, parentZone.right, parentZone.bottom);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);

    RECT pzText = parentZone;
    InflateRect(&pzText, -10, -8);
    wchar_t pzBuf[256] = {};
    swprintf_s(pzBuf, L"Main_Parent (Direct Client Area)\nHWND=0x%p%s\nNo child window under cursor.\nClick to focus parent.",
        static_cast<void*>(hwnd), parentFocused ? L"  [FOCUSED]" : L"");
    DrawTextW(hdc, pzBuf, -1, &pzText, DT_LEFT | DT_TOP | DT_WORDBREAK);

    // Recent event log panel at bottom.
    RECT logBox{ 12, 375, rc.right - 12, rc.bottom - 12 };
    HBRUSH logBg = CreateSolidBrush(RGB(24, 24, 28));
    FillRect(hdc, &logBox, logBg);
    DeleteObject(logBg);

    SetTextColor(hdc, RGB(220, 235, 220));
    RECT logText = logBox;
    InflateRect(&logText, -8, -6);

    std::ostringstream logOss;
    logOss << "Recent Events (full output in console):\n";
    for (const auto& line : g_app.recentLogs) {
        logOss << line << "\n";
    }
    const std::string logUtf8 = logOss.str();
    int wlen = MultiByteToWideChar(CP_UTF8, 0, logUtf8.data(), static_cast<int>(logUtf8.size()), nullptr, 0);
    if (wlen > 0) {
        std::wstring logWide(static_cast<size_t>(wlen), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, logUtf8.data(), static_cast<int>(logUtf8.size()), logWide.data(), wlen);
        DrawTextW(hdc, logWide.c_str(), -1, &logText, DT_LEFT | DT_TOP | DT_NOPREFIX);
    }

    SelectObject(hdc, oldFont);
    DeleteObject(font);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_INPUT) {
        HandleRawInput(reinterpret_cast<HRAWINPUT>(lParam));
        return 0;
    }

    if (IsInterestingWindowMessage(msg)) {
        RecordWndProcStats(msg, wParam);
        std::ostringstream oss;
        oss << "[WNDPROC] " << FormatHwndTag(hwnd) << " "
            << FormatMsgDetails(msg, wParam, lParam);
        PushLog(oss.str());
    }

    switch (msg) {
    case WM_LBUTTONDOWN:
        SetFocus(hwnd);
        g_app.dirtyUi = true;
        return 0;

    case WM_KEYDOWN:
        switch (wParam) {
        case VK_ESCAPE:
            PostQuitMessage(0);
            return 0;
        case 'H':
            g_app.consumeWheelInChild = !g_app.consumeWheelInChild;
            PushLog(std::string("[TOGGLE] Child consume wheel = ") + (g_app.consumeWheelInChild ? "ON (return 0)" : "OFF (DefWindowProc)"));
            return 0;
        case 'S':
            ToggleParentHScrollStyle();
            return 0;
        case 'I':
            g_app.logRawHid = !g_app.logRawHid;
            PushLog(std::string("[TOGGLE] RawInput HID logging = ") + (g_app.logRawHid ? "ON" : "OFF"));
            return 0;
        case 'K':
            g_app.logKeyboardLL = !g_app.logKeyboardLL;
            PushLog(std::string("[TOGGLE] WH_KEYBOARD_LL logging = ") + (g_app.logKeyboardLL ? "ON" : "OFF"));
            return 0;
        case 'M':
            g_app.logRawMouseMove = !g_app.logRawMouseMove;
            PushLog(std::string("[TOGGLE] RawInput mouse move logging = ") + (g_app.logRawMouseMove ? "ON" : "OFF"));
            return 0;
        case 'V':
            g_app.verboseWindowMsgs = !g_app.verboseWindowMsgs;
            PushLog(std::string("[TOGGLE] Verbose window messages = ") + (g_app.verboseWindowMsgs ? "ON" : "OFF"));
            return 0;
        case 'C':
            g_app.stats = EventStats{};
            g_app.recentLogs.clear();
            g_app.dirtyUi = true;
            std::printf("\n--- CLEARED ---\n");
            std::fflush(stdout);
            return 0;
        default:
            break;
        }
        return 0;

    case WM_MOUSEHWHEEL:
    case WM_MOUSEWHEEL:
    case WM_HSCROLL:
    case WM_VSCROLL:
        return 0;

    case WM_TIMER:
        if (wParam == kTimerRedrawId && g_app.dirtyUi) {
            g_app.dirtyUi = false;
            InvalidateRect(g_app.mainWnd, nullptr, FALSE);
            if (g_app.childPlain) InvalidateRect(g_app.childPlain, nullptr, FALSE);
            if (g_app.childNested) InvalidateRect(g_app.childNested, nullptr, FALSE);
            if (g_app.childHScroll) InvalidateRect(g_app.childHScroll, nullptr, FALSE);
        }
        return 0;

    case WM_PAINT:
        PaintMainWindow(hwnd);
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void PrintDiagnosticGuide()
{
    std::printf("\n=== How to Read the Output ===\n");
    std::printf("  1. [RAW_HID:LOGITECH] appears, but NO [RAW_MOUSE] RI_MOUSE_HWHEEL:\n");
    std::printf("       -> Logi Options+ diverted thumb wheel into HID++ vendor reports (0xFF00/0xFF43).\n");
    std::printf("  2. [WH_MOUSE_LL] WM_MOUSEHWHEEL injected=YES:\n");
    std::printf("       -> Logi Options+ is translating thumb wheel via SendInput/mouse_event.\n");
    std::printf("  3. NO [WH_MOUSE_LL], but [CALLWND/Sent] or [GETMSG/Posted] appears:\n");
    std::printf("       -> Logi Options+ is posting/sending WM_MOUSEHWHEEL or WM_HSCROLL directly to a window!\n");
    std::printf("       -> Compare 'target=' vs 'under=' vs 'focus=' to see WHICH HWND receives it.\n");
    std::printf("  4. Child_HScroll behaves differently from Child_Plain:\n");
    std::printf("       -> Logi Options+ inspects WS_HSCROLL / scrollbar info to pick message or target.\n");
    std::printf("  5. [WH_KEYBOARD_LL] injected=YES appears:\n");
    std::printf("       -> Thumb wheel is mapped to a keyboard shortcut in Logi Options+.\n");
    std::printf("  6. Nothing appears in WndProc, only [RAW_HID:LOGITECH]:\n");
    std::printf("       -> Check UIPI (Admin elevation mismatch) or Logi Options+ app profile.\n\n");
    std::fflush(stdout);
}

} // namespace

int main(int argc, char** argv)
{
    bool probeOnly = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--probe") == 0) {
            probeOnly = true;
        }
    }

    SetConsoleOutputCP(CP_UTF8);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    std::printf("=================================================================\n");
    std::printf("  Mouse 2nd Wheel (Logitech MX Master) Input Path Diagnostic\n");
    std::printf("=================================================================\n");
    std::printf("Process PID=%lu  Elevated(Admin)=%s\n\n",
        GetCurrentProcessId(), IsProcessElevated() ? "YES (watch for UIPI!)" : "NO");

    PrintRunningLogitechProcesses();

    HINSTANCE hInst = GetModuleHandleW(nullptr);

    WNDCLASSEXW mainWc{};
    mainWc.cbSize = sizeof(mainWc);
    mainWc.style = CS_HREDRAW | CS_VREDRAW;
    mainWc.lpfnWndProc = MainWndProc;
    mainWc.hInstance = hInst;
    mainWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    mainWc.lpszClassName = L"TestMouseHWheelMainClass";
    if (!RegisterClassExW(&mainWc)) {
        std::printf("RegisterClassExW(main) failed: %lu\n", GetLastError());
        return 1;
    }

    WNDCLASSEXW childWc{};
    childWc.cbSize = sizeof(childWc);
    childWc.style = CS_HREDRAW | CS_VREDRAW;
    childWc.lpfnWndProc = ChildWndProc;
    childWc.hInstance = hInst;
    childWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    childWc.lpszClassName = L"TestMouseHWheelChildClass";
    if (!RegisterClassExW(&childWc)) {
        std::printf("RegisterClassExW(child) failed: %lu\n", GetLastError());
        return 1;
    }

    g_app.mainWnd = CreateWindowExW(
        0,
        mainWc.lpszClassName,
        L"Mouse 2nd Wheel Diagnostic (Logitech MX Master / HWheel / RawInput / Hooks)",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 980, 680,
        nullptr, nullptr, hInst, nullptr);
    if (!g_app.mainWnd) {
        std::printf("CreateWindowExW(main) failed: %lu\n", GetLastError());
        return 1;
    }

    g_app.childPlain = CreateWindowExW(
        0, childWc.lpszClassName, L"Child_Plain",
        WS_CHILD | WS_VISIBLE | WS_BORDER | WS_CLIPCHILDREN,
        16, 140, 300, 220,
        g_app.mainWnd, nullptr, hInst, nullptr);

    g_app.childNested = CreateWindowExW(
        0, childWc.lpszClassName, L"Child_Nested",
        WS_CHILD | WS_VISIBLE | WS_BORDER,
        24, 95, 250, 105,
        g_app.childPlain, nullptr, hInst, nullptr);

    g_app.childHScroll = CreateWindowExW(
        0, childWc.lpszClassName, L"Child_HScroll",
        WS_CHILD | WS_VISIBLE | WS_BORDER | WS_HSCROLL | WS_VSCROLL,
        332, 140, 300, 220,
        g_app.mainWnd, nullptr, hInst, nullptr);

    if (g_app.childHScroll) {
        SCROLLINFO si{};
        si.cbSize = sizeof(si);
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        si.nMin = 0;
        si.nMax = 1000;
        si.nPage = 100;
        si.nPos = 500;
        SetScrollInfo(g_app.childHScroll, SB_HORZ, &si, TRUE);
        SetScrollInfo(g_app.childHScroll, SB_VERT, &si, TRUE);
    }

    EnumerateAndRegisterRawInput(g_app.mainWnd);

    DWORD tid = GetCurrentThreadId();
    g_app.hMouseLL = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, hInst, 0);
    g_app.hKeyboardLL = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, hInst, 0);
    g_app.hGetMessage = SetWindowsHookExW(WH_GETMESSAGE, GetMsgHookProc, nullptr, tid);
    g_app.hCallWndProc = SetWindowsHookExW(WH_CALLWNDPROC, CallWndHookProc, nullptr, tid);

    std::printf("\n=== Installed Hooks ===\n");
    std::printf("  WH_MOUSE_LL    : %s\n", g_app.hMouseLL ? "OK" : "FAIL");
    std::printf("  WH_KEYBOARD_LL : %s\n", g_app.hKeyboardLL ? "OK" : "FAIL");
    std::printf("  WH_GETMESSAGE  : %s\n", g_app.hGetMessage ? "OK" : "FAIL");
    std::printf("  WH_CALLWNDPROC : %s\n", g_app.hCallWndProc ? "OK" : "FAIL");
    std::printf("\n=== Test Windows ===\n");
    std::printf("  Main_Parent   = 0x%p\n", static_cast<void*>(g_app.mainWnd));
    std::printf("  Child_Plain   = 0x%p\n", static_cast<void*>(g_app.childPlain));
    std::printf("  Child_Nested  = 0x%p\n", static_cast<void*>(g_app.childNested));
    std::printf("  Child_HScroll = 0x%p\n", static_cast<void*>(g_app.childHScroll));

    PrintDiagnosticGuide();

    if (!probeOnly) {
        SetTimer(g_app.mainWnd, kTimerRedrawId, 60, nullptr);
        ShowWindow(g_app.mainWnd, SW_SHOW);
        UpdateWindow(g_app.mainWnd);

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (g_app.hCallWndProc) UnhookWindowsHookEx(g_app.hCallWndProc);
    if (g_app.hGetMessage) UnhookWindowsHookEx(g_app.hGetMessage);
    if (g_app.hKeyboardLL) UnhookWindowsHookEx(g_app.hKeyboardLL);
    if (g_app.hMouseLL) UnhookWindowsHookEx(g_app.hMouseLL);

    return 0;
}
