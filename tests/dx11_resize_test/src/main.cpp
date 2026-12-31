// DX11 Resize Test — VBox GPU Bridge (Track A1.5a validation)
//
// Exercises the swapchain destroy/recreate path:
//   - Initial swapchain at 800x600
//   - Every RESIZE_INTERVAL_FRAMES, cycle to next size in g_sizes[]
//   - DXVK responds to ResizeBuffers with vkDestroySwapchainKHR +
//     vkCreateSwapchainKHR, exercising VN_CMD_BRIDGE_DestroySwapchain
//
// Validation:
//   - Host VRAM / map counts (visible in dashboard / DIAG) stay flat across cycles
//   - No crashes / glitches on resize
//   - Final cleanup releases all resources cleanly

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include <cstdlib>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxgi.lib")

struct Size { uint32_t w, h; const char* label; };
static const Size g_sizes[] = {
    {  800,  600, "800x600"   },
    { 1280,  720, "1280x720"  },
    { 1920, 1080, "1920x1080" },
    {  640,  480, "640x480"   },
};
static constexpr int NUM_SIZES = sizeof(g_sizes) / sizeof(g_sizes[0]);
static constexpr int RESIZE_INTERVAL_FRAMES = 180; // ~3s @ 60 FPS
static constexpr int MAX_CYCLES = 30; // 30 resize cycles, then exit

static bool g_running = true;

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CLOSE: g_running = false; PostQuitMessage(0); return 0;
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) { g_running = false; PostQuitMessage(0); }
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

struct Vertex { float x, y, z; float r, g, b; };

static const char* g_vsSource = R"(
struct VS_IN  { float3 pos : POSITION; float3 col : COLOR; };
struct VS_OUT { float4 pos : SV_Position; float3 col : COLOR; };
VS_OUT main(VS_IN i) {
    VS_OUT o;
    o.pos = float4(i.pos, 1.0);
    o.col = i.col;
    return o;
}
)";

static const char* g_psSource = R"(
float4 main(float4 pos : SV_Position, float3 col : COLOR) : SV_Target {
    return float4(col, 1.0);
}
)";

static ID3DBlob* compileShader(const char* source, const char* target) {
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = D3DCompile(source, strlen(source), nullptr, nullptr, nullptr,
                            "main", target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                            &blob, &errors);
    if (FAILED(hr)) {
        if (errors) {
            fprintf(stderr, "Shader compile error: %s\n", (char*)errors->GetBufferPointer());
            errors->Release();
        }
        return nullptr;
    }
    if (errors) errors->Release();
    return blob;
}

int main(int argc, char** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    const int interval = argc > 1 ? atoi(argv[1]) : RESIZE_INTERVAL_FRAMES;
    const int cycles = argc > 2 ? atoi(argv[2]) : MAX_CYCLES;
    if (interval < 2 || interval > 10000 || cycles < 1 || cycles > MAX_CYCLES) return 2;
    const bool check = getenv("VBOXGPU_CHECK_FRAMES") != nullptr;
    fprintf(stderr, "[Resize Test] Starting. Will cycle through %d resolutions, %d cycles total.\n",
            NUM_SIZES, cycles);

    HINSTANCE hInst = GetModuleHandle(nullptr);
    WNDCLASSEXA wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = "DX11ResizeTest";
    RegisterClassExA(&wc);

    uint32_t curW = g_sizes[0].w, curH = g_sizes[0].h;
    RECT rect = { 0, 0, (LONG)curW, (LONG)curH };
    // A bordered 1080p window on Win7 can be clamped to 1058 client rows.
    // Use a borderless window to exercise the exact requested back buffer.
    constexpr DWORD style = WS_POPUP;
    AdjustWindowRect(&rect, style, FALSE);
    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "DX11 Resize Test",
                                style, 0, 0,
                                rect.right - rect.left, rect.bottom - rect.top,
                                nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return 1;
    ShowWindow(hwnd, SW_SHOW);

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 2;
    scd.BufferDesc.Width = curW;
    scd.BufferDesc.Height = curH;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferDesc.RefreshRate = { 60, 1 };
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* swapchain = nullptr;
    D3D_FEATURE_LEVEL featureLevel;

    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        0, nullptr, 0, D3D11_SDK_VERSION,
        &scd, &swapchain, &device, &featureLevel, &ctx);
    if (FAILED(hr)) {
        fprintf(stderr, "[Resize Test] D3D11CreateDeviceAndSwapChain failed: 0x%08X\n", hr);
        return 1;
    }

    fprintf(stderr, "[Resize Test] feature level=%04x\n", featureLevel);
    if (featureLevel < D3D_FEATURE_LEVEL_11_0) return 3;
    using SampleFn = void (*)(uint32_t*);
    auto sample = (SampleFn)GetProcAddress(GetModuleHandleA("vbox_vulkan.dll"), "vboxGetFrameSample");
    if (check) {
        char exe[MAX_PATH]{};
        if (!GetModuleFileNameA(nullptr, exe, MAX_PATH) || !strrchr(exe, '\\')) return 4;
        strrchr(exe, '\\')[1] = 0;
        for (auto dll : {"d3d11.dll", "dxgi.dll", "vulkan-1.dll", "vbox_vulkan.dll", "d3dcompiler_47.dll"}) {
            char path[MAX_PATH]{};
            HMODULE mod = GetModuleHandleA(dll);
            if (!mod || !GetModuleFileNameA(mod, path, MAX_PATH) ||
                _strnicmp(exe, path, strlen(exe)) || _stricmp(path + strlen(exe), dll)) {
                fprintf(stderr, "Unexpected module %s at %s\n", dll, path);
                return 4;
            }
            fprintf(stderr, "[Resize Test] module=%s\n", path);
        }
    }
    if (check && !sample) { fprintf(stderr, "Missing bridge sample hook\n"); return 4; }
    // RTV / viewport (recreated after each resize)
    ID3D11RenderTargetView* rtv = nullptr;
    auto buildRtvAndViewport = [&]() {
        if (rtv) { rtv->Release(); rtv = nullptr; }
        ID3D11Texture2D* bb = nullptr;
        if (FAILED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) return false;
        D3D11_TEXTURE2D_DESC desc{};
        bb->GetDesc(&desc);
        HRESULT result = device->CreateRenderTargetView(bb, nullptr, &rtv);
        bb->Release();
        if (FAILED(result) || desc.Width != curW || desc.Height != curH) return false;
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = { 0, 0, (FLOAT)curW, (FLOAT)curH, 0, 1 };
        ctx->RSSetViewports(1, &vp);
        return true;
    };
    if (!buildRtvAndViewport()) return 5;

    // Shaders, IL, VB
    ID3DBlob* vsBlob = compileShader(g_vsSource, "vs_5_0");
    ID3DBlob* psBlob = compileShader(g_psSource, "ps_5_0");
    if (!vsBlob || !psBlob) {
        fprintf(stderr, "[Resize Test] Shader compile failed\n");
        return 1;
    }
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    if (FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs))) return 6;
    if (FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps))) return 6;

    D3D11_INPUT_ELEMENT_DESC inputDesc[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR",    0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ID3D11InputLayout* inputLayout = nullptr;
    if (FAILED(device->CreateInputLayout(inputDesc, 2, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &inputLayout))) return 6;
    vsBlob->Release();
    psBlob->Release();

    ctx->IASetInputLayout(inputLayout);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);

    Vertex vertices[] = {
        {  0.0f,  0.7f, 0.0f, 1, 0, 0 },
        // Clockwise in clip space for the default D3D11 rasterizer.
        {  0.7f, -0.5f, 0.0f, 0, 0, 1 },
        { -0.7f, -0.5f, 0.0f, 0, 1, 0 },
    };
    D3D11_BUFFER_DESC vbd{};
    vbd.ByteWidth = sizeof(vertices);
    vbd.Usage = D3D11_USAGE_DEFAULT;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vsd{vertices};
    ID3D11Buffer* vb = nullptr;
    if (FAILED(device->CreateBuffer(&vbd, &vsd, &vb))) return 6;
    UINT stride = sizeof(Vertex), offset = 0;
    ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // The actual resize logic
    auto doResize = [&](uint32_t newW, uint32_t newH, const char* label) {
        // Detach the RTV first; ResizeBuffers fails if back buffer is still bound.
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        if (rtv) { rtv->Release(); rtv = nullptr; }

        // Resize the host window so DXVK queries match.
        RECT r2 = { 0, 0, (LONG)newW, (LONG)newH };
        AdjustWindowRect(&r2, style, FALSE);
        if (!SetWindowPos(hwnd, nullptr, 0, 0, r2.right - r2.left, r2.bottom - r2.top,
                          SWP_NOMOVE | SWP_NOZORDER)) return false;
        RECT client{};
        if (!GetClientRect(hwnd, &client) || UINT(client.right) != newW || UINT(client.bottom) != newH) {
            fprintf(stderr, "Window clamped to %ldx%ld, requested %s\n", client.right, client.bottom, label);
            return false;
        }

        HRESULT rhr = swapchain->ResizeBuffers(2, newW, newH,
                                               DXGI_FORMAT_R8G8B8A8_UNORM, 0);
        if (FAILED(rhr)) {
            fprintf(stderr, "[Resize Test] ResizeBuffers(%s) FAILED: 0x%08X\n", label, rhr);
            return false;
        }
        curW = newW; curH = newH;
        return buildRtvAndViewport();
    };

    fprintf(stderr, "[Resize Test] Setup complete. Cycling resolutions every %d frames.\n",
            interval);

    MSG msg{};
    uint32_t frameCount = 0;
    int sizeIdx = 0;
    int cyclesDone = 0;
    bool passed = false, verified = false;
    int framesSinceResize = 0;
    uint32_t snapshot[5]{}, previous = 0;
    DWORD started = GetTickCount();

    while (g_running) {
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (!g_running) break;

        if (framesSinceResize >= interval && verified) {
            if (cyclesDone == cycles) {
                passed = true;
                break;
            }
            sizeIdx = (sizeIdx + 1) % NUM_SIZES;
            const Size& sz = g_sizes[sizeIdx];
            if (getenv("VBOXGPU_TEST_RESIZE_FAIL") || !doResize(sz.w, sz.h, sz.label)) {
                fprintf(stderr, "[Resize Test] FATAL: resize failed, exiting\n");
                break;
            }
            ++cyclesDone;
            framesSinceResize = 0;
            verified = false;
            previous = snapshot[0];
            started = GetTickCount();
        }
        float clearColor[4] = {
            ((sizeIdx & 1) ? 0.2f : 0.0f),
            ((sizeIdx & 2) ? 0.2f : 0.0f),
            0.1f, 1.0f
        };
        ctx->ClearRenderTargetView(rtv, clearColor);
        ctx->Draw(3, 0);
        HRESULT presented = swapchain->Present(1, 0);
        if (presented != S_OK || FAILED(device->GetDeviceRemovedReason())) {
            fprintf(stderr, "Present failed hr=%08x removed=%08x\n", presented, device->GetDeviceRemovedReason());
            break;
        }
        ++framesSinceResize;
        if (!verified) {
            if (check) sample(snapshot);
            const uint32_t corner = snapshot[3], center = snapshot[4];
            auto nearByte = [](uint32_t pixel, int shift, int expected) {
                return abs(int((pixel >> shift) & 255) - expected) <= 6;
            };
            verified = !check || (snapshot[0] > previous && snapshot[1] == curW && snapshot[2] == curH &&
                nearByte(corner, 16, (sizeIdx & 1) ? 51 : 0) &&
                nearByte(corner, 8, (sizeIdx & 2) ? 51 : 0) && nearByte(corner, 0, 26) &&
                nearByte(center, 16, 106) && nearByte(center, 8, 74) && nearByte(center, 0, 74));
            if (verified)
                fprintf(stderr, "[Resize Test] OK cycle=%d size=%ux%u sample=%u bg=%08x center=%08x\n",
                        cyclesDone, curW, curH, snapshot[0], corner, center);
            else if (GetTickCount() - started > 10000) {
                fprintf(stderr, "Frame mismatch expected=%ux%u got=%ux%u bg=%08x center=%08x\n",
                        curW, curH, snapshot[1], snapshot[2], corner, center);
                break;
            }
        }
        frameCount++;
    }

    // Cleanup
    if (rtv) rtv->Release();
    if (vb) vb->Release();
    if (inputLayout) inputLayout->Release();
    if (vs) vs->Release();
    if (ps) ps->Release();
    if (swapchain) swapchain->Release();
    if (ctx) ctx->Release();
    if (device) device->Release();
    DestroyWindow(hwnd);

    fprintf(stderr, "[Resize Test] Done. cycles=%d frames=%u\n", cyclesDone, frameCount);
    if (!passed || cyclesDone != cycles) return 7;
    fprintf(stderr, "[Resize Test] PASS cycles=%d pixelCheck=%d\n", cyclesDone, int(check));
    return 0;
}
