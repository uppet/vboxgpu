// Exercise two DXGI swapchains on one device without a browser or media files.
// Run on an unlocked desktop, with the two small windows unobscured.
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <vector>

using Microsoft::WRL::ComPtr;
static void check(HRESULT hr, const char* call) {
    if (FAILED(hr)) {
        std::fprintf(stderr, "%s failed: %08x\n", call, unsigned(hr));
        std::exit(1);
    }
}
#define CHECK(x) check((x), #x)

static void pump() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    Sleep(12);
}

struct Window {
    HWND hwnd{};
    ComPtr<IDXGISwapChain> chain;
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11Texture2D> back;
    std::vector<UINT> pixels;
    UINT pitch{};
    bool clearOnly{};

    void init(IDXGIFactory* factory, ID3D11Device* device, int x, UINT width, bool clear) {
        hwnd = CreateWindowW(L"STATIC", L"VBoxGPU test", WS_POPUP, x, 80, width, 180,
                             nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!hwnd) std::exit(2);
        DXGI_SWAP_CHAIN_DESC sc{};
        sc.BufferDesc.Width = width;
        sc.BufferDesc.Height = 180;
        sc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sc.SampleDesc.Count = 1;
        sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc.BufferCount = 2;
        sc.OutputWindow = hwnd;
        sc.Windowed = TRUE;
        sc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        CHECK(factory->CreateSwapChain(device, &sc, &chain));
        clearOnly = clear;
        pitch = width * 4;
        pixels.resize(width * 180);
        CHECK(chain->GetBuffer(0, IID_PPV_ARGS(&back)));
        if (clearOnly) CHECK(device->CreateRenderTargetView(back.Get(), nullptr, &target));
    }

    void draw(ID3D11DeviceContext* ctx, const float* color) {
        if (clearOnly) {
            ctx->ClearRenderTargetView(target.Get(), color);
        } else {
            UINT value = color[0] ? 0xffff0000 : color[1] ? 0xff00ff00 : 0xff0000ff;
            std::fill(pixels.begin(), pixels.end(), value);
            ctx->UpdateSubresource(back.Get(), 0, nullptr, pixels.data(), pitch, 0);
            ctx->Flush();
        }
        CHECK(chain->Present(0, 0));
    }

    ~Window() {
        target.Reset();
        back.Reset();
        chain.Reset();
        if (hwnd) DestroyWindow(hwnd);
    }
};

static int phase(ID3D11DeviceContext* ctx, Window& front, Window& hidden, bool blue) {
    ShowWindow(hidden.hwnd, SW_HIDE);
    ShowWindow(front.hwnd, SW_SHOWNOACTIVATE);
    const float visible[] = {0, blue ? 0.f : 1.f, blue ? 1.f : 0.f, 1}, red[] = {1, 0, 0, 1};
    int good = 0, bad = 0;
    for (int i = 0; i < 70; ++i) {
        front.draw(ctx, visible);
        pump();
        hidden.draw(ctx, red);
        pump();
        if (i < 20) continue;
        HDC dc = GetDC(front.hwnd);
        COLORREF pixel = dc ? GetPixel(dc, 80, 80) : CLR_INVALID;
        if (dc) ReleaseDC(front.hwnd, dc);
        if (pixel == (blue ? RGB(0, 0, 255) : RGB(0, 255, 0))) ++good;
        else ++bad;
    }
    std::printf("visible %s=%d unexpected=%d\n", blue ? "blue" : "green", good, bad);
    return bad;
}

int main(int argc, char** argv) {
    const bool clear = argc == 2 && !std::strcmp(argv[1], "--clear");
    if (argc > 1 && !clear) return 4;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr,
                           0, D3D11_SDK_VERSION, &device, nullptr, &ctx));
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory> factory;
    CHECK(device.As(&dxgi));
    CHECK(dxgi->GetAdapter(&adapter));
    CHECK(adapter->GetParent(IID_PPV_ARGS(&factory)));
    Window a, b;
    a.init(factory.Get(), device.Get(), 80, 320, clear);
    b.init(factory.Get(), device.Get(), 420, 280, clear);
    int errors = phase(ctx.Get(), a, b, false);
    errors += phase(ctx.Get(), b, a, true);
    return errors ? 3 : 0;
}
