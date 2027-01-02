// D3D11 shared render target and large staging-readback regression.
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdio>
#include <initializer_list>
#include <cstring>
using Microsoft::WRL::ComPtr;
#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) { \
    printf("FAIL %s hr=%08x\n", #call, unsigned(hr_)); return 1; } } while (0)

int main(int argc, char** argv) {
    bool local = argc > 1 && !strcmp(argv[1], "--expect-local");
    ComPtr<ID3D11Device> device;
    CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr));
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 1920;
    desc.Height = 1080;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    ComPtr<ID3D11Texture2D> texture, opened;
    CHECK(device->CreateTexture2D(&desc, nullptr, &texture));
    ComPtr<IDXGIResource> resource;
    CHECK(texture.As(&resource));
    HANDLE handle = nullptr;
    HRESULT hr = resource->GetSharedHandle(&handle);
    printf("GetSharedHandle hr=%08x valid=%d\n", unsigned(hr), handle != nullptr);
    if (local) {
        if (hr != E_INVALIDARG || handle) return 2;
        puts("PASS local BGRA");
        return 0;
    }
    if (FAILED(hr) || !handle) return 3;
    CHECK(device->OpenSharedResource(handle, IID_PPV_ARGS(&opened)));
    D3D11_TEXTURE2D_DESC actual{};
    opened->GetDesc(&actual);
    if (actual.Width != desc.Width || actual.Height != desc.Height ||
        actual.Format != desc.Format || actual.BindFlags != desc.BindFlags) return 4;
    puts("PASS OpenSharedResource BGRA 1920x1080");
    // Verify both sides of every band and the last pixel of a full UHD frame.
    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    for (UINT height : {1608u, 2160u}) {
        desc.Width = 3840;
        desc.Height = height;
        desc.MiscFlags = 0;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        desc.CPUAccessFlags = 0;
        desc.Usage = D3D11_USAGE_DEFAULT;
        ComPtr<ID3D11Texture2D> src, stage;
        ComPtr<ID3D11RenderTargetView> target;
        CHECK(device->CreateTexture2D(&desc, nullptr, &src));
        CHECK(device->CreateRenderTargetView(src.Get(), nullptr, &target));
        const float color[] = {1, 0, 1, 1};
        ctx->ClearRenderTargetView(target.Get(), color);
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.Usage = D3D11_USAGE_STAGING;
        CHECK(device->CreateTexture2D(&desc, nullptr, &stage));
        ctx->CopyResource(stage.Get(), src.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        CHECK(ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &map));
        bool good = map.RowPitch >= desc.Width * 4;
        for (UINT y = 0; good && y < height; ++y) {
            auto row = reinterpret_cast<const UINT*>(static_cast<const BYTE*>(map.pData) + y * map.RowPitch);
            good = row[0] == 0xffff00ff && row[desc.Width-1] == 0xffff00ff;
        }
        ctx->Unmap(stage.Get(), 0);
        if (!good) { printf("FAIL BGRA readback height=%u\n", height); return 5; }
        printf("PASS BGRA readback 3840x%u\n", height);
    }
    return 0;
}
