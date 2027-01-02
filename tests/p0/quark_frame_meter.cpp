// Run inside w7 with the Quark Flutter player in front. No image files.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

static bool quarkPlayer(HWND window) {
    wchar_t cls[80]{};
    if (!window || !GetClassNameW(window, cls, 80) ||
        wcscmp(cls, L"FLUTTER_RUNNER_WIN32_WINDOW") != 0)
        return false;
    HWND view = FindWindowExW(window, nullptr, L"FLUTTERVIEW", nullptr);
    if (!view || !IsWindowVisible(view)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;
    wchar_t path[MAX_PATH]{};
    DWORD count = MAX_PATH;
    BOOL ok = QueryFullProcessImageNameW(proc, 0, path, &count);
    CloseHandle(proc);
    auto name = ok ? wcsrchr(path, L'\\') : nullptr;
    return name && !_wcsicmp(name + 1, L"quark.exe");
}

int main(int argc, char** argv) {
    const int seconds = argc == 2 ? atoi(argv[1]) : 0;
    if (seconds < 1 || seconds > 600) {
        fprintf(stderr, "Usage: quark_frame_meter.exe <1-600 seconds>\n");
        return 1;
    }
    SetProcessDPIAware();
    constexpr int w = 144, h = 72;
    HDC screen = GetDC(nullptr);
    if (!screen) return 2;
    HDC target = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = w;
    info.bmiHeader.biHeight = -h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* data = nullptr;
    auto bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &data, nullptr, 0);
    auto old = target && bitmap ? SelectObject(target, bitmap) : nullptr;
    unsigned samples = 0, black = 0, transitions = 0;
    if (old) {
        SetStretchBltMode(target, COLORONCOLOR);
        const auto start = GetTickCount64();
        const bool timer = timeBeginPeriod(1) == TIMERR_NOERROR;
        DWORD last = 0;
        HWND previous = nullptr;
        bool wasBlack = false;
        for (; GetTickCount64() - start < 1000ULL * seconds; Sleep(8)) {
            HWND window = GetForegroundWindow();
            RECT r{};
            POINT p{};
            if (!quarkPlayer(window) || !GetClientRect(window, &r) ||
                !ClientToScreen(window, &p) || r.right < 400 || r.bottom < 225 ||
                p.x < 0 || p.y < 0 || p.x + r.right > GetSystemMetrics(SM_CXSCREEN) ||
                p.y + r.bottom > GetSystemMetrics(SM_CYSCREEN)) {
                previous = nullptr;
                Sleep(20);
                continue;
            }
            if (!StretchBlt(target, 0, 0, w, h, screen, p.x + r.right / 10,
                    p.y + r.bottom / 10, r.right * 8 / 10, r.bottom * 8 / 10, SRCCOPY) ||
                !GdiFlush() || window != GetForegroundWindow()) {
                previous = nullptr;
                continue;
            }
            DWORD sig = 0, mask = 0;
            for (int i = 0; i < w * h; ++i) {
                DWORD rgb = static_cast<DWORD*>(data)[i] & 0xffffff;
                sig = (sig * 16777619u) ^ rgb;
                mask |= rgb;
            }
            bool isBlack = mask == 0;
            if (previous == window && !wasBlack && isBlack) ++transitions;
            if (previous != window || last != sig || wasBlack != isBlack || samples % 80 == 0)
                printf("%llu %ldx%ld %08lx black=%d\n", GetTickCount64() - start,
                       r.right, r.bottom, sig, int(isBlack));
            last = sig;
            wasBlack = isBlack;
            previous = window;
            black += isBlack;
            ++samples;
        }
        if (timer) timeEndPeriod(1);
        SelectObject(target, old);
    }
    if (bitmap) DeleteObject(bitmap);
    if (target) DeleteDC(target);
    ReleaseDC(nullptr, screen);
    fprintf(stderr, "samples=%u black=%u transitions=%u\n", samples, black, transitions);
    return samples ? 0 : 2;
}
