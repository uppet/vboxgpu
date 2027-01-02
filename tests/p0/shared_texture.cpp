// cl /EHsc /std:c++17 shared_texture.cpp d3d11.lib dxgi.lib
// Run alongside the test DXVK/ICD and set the same environment as video.py.
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do {HRESULT h_=(x);if(h_!=S_OK){fprintf(stderr,"line %d: %s => %08x\n",__LINE__,#x,unsigned(h_));return __LINE__;}}while(0)
int main(int argc,char** argv){
    const bool child=argc>1;
    bool nt=child && atoi(argv[2]);
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    CHECK(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&dev,nullptr,&ctx));
    constexpr UINT w=128,h=72;
    constexpr UINT64 key=0x100000009ull;
    for(int mode=0;mode<(child?1:3);mode++){
        if(!child)nt=mode==2;
        bool keyed=child?atoi(argv[3])!=0:mode!=0;
        D3D11_TEXTURE2D_DESC d{};
        d.Width=w;d.Height=h;d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;
        d.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
        d.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET;
        d.MiscFlags=keyed?D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX:D3D11_RESOURCE_MISC_SHARED;
        if(nt)d.MiscFlags|=D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        ComPtr<ID3D11Texture2D> t;
        HANDLE handle=nullptr;
        if(child){
            handle=HANDLE(uintptr_t(_strtoui64(argv[1],nullptr,10)));
            if(nt){
                ComPtr<ID3D11Device1> d1;CHECK(dev.As(&d1));
                CHECK(d1->OpenSharedResource1(handle,IID_PPV_ARGS(&t)));
            }else CHECK(dev->OpenSharedResource(handle,IID_PPV_ARGS(&t)));
        }else{
            CHECK(dev->CreateTexture2D(&d,nullptr,&t));
            ComPtr<IDXGIResource1> r;
            CHECK(t.As(&r));
            if(nt){
                SECURITY_ATTRIBUTES attr{sizeof(attr),nullptr,TRUE};
                CHECK(r->CreateSharedHandle(&attr,DXGI_SHARED_RESOURCE_READ|DXGI_SHARED_RESOURCE_WRITE,nullptr,&handle));
            }else CHECK(r->GetSharedHandle(&handle));
            if(!handle)return 100;
        }
        ComPtr<IDXGIKeyedMutex> mutex;
        if(keyed){
            CHECK(t.As(&mutex));
            if(mutex->AcquireSync(1234,5)!=WAIT_TIMEOUT)return 101;
            CHECK(mutex->AcquireSync(child?key:0,2000));
        }
        auto write=[&](unsigned seed){
            std::vector<unsigned> pixels(w*h);
            for(UINT i=0;i<w*h;i++)pixels[i]=i*7+seed;
            ctx->UpdateSubresource(t.Get(),0,nullptr,pixels.data(),4*w,0);
            ctx->Flush();
        };
        auto verify=[&](unsigned seed)->int{
            D3D11_TEXTURE2D_DESC s=d;
            s.Usage=D3D11_USAGE_STAGING;s.BindFlags=0;s.MiscFlags=0;s.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> copy;CHECK(dev->CreateTexture2D(&s,nullptr,&copy));
            ctx->CopyResource(copy.Get(),t.Get());
            D3D11_MAPPED_SUBRESOURCE m{};
            CHECK(ctx->Map(copy.Get(),0,D3D11_MAP_READ,0,&m));
            for(UINT y=0;y<h;y++)for(UINT x=0;x<w;x++){
                unsigned v=((unsigned*)((char*)m.pData+y*m.RowPitch))[x];
                unsigned expected=(y*w+x)*7+seed;
                if(v!=expected){
                    fprintf(stderr,"mode=%d child=%d pixel %u,%u: %08x expected %08x\n",mode,child,x,y,v,expected);
                    return 102;
                }
            }
            ctx->Unmap(copy.Get(),0);
            return 0;
        };
        if(child){
            CHECK(verify(0xff133700));
            write(0xff800080);
            if(keyed)CHECK(mutex->ReleaseSync(2));
        }else{
            write(0xff133700);
            if(keyed)CHECK(mutex->ReleaseSync(key));
            char path[MAX_PATH];GetModuleFileNameA(nullptr,path,MAX_PATH);
            std::string line="child "+std::to_string(uintptr_t(handle))+" "+std::to_string(nt)+" "+std::to_string(keyed);
            STARTUPINFOA si{sizeof(si)};PROCESS_INFORMATION pi{};
            if(!CreateProcessA(path,line.data(),nullptr,nullptr,nt,0,nullptr,nullptr,&si,&pi))return 104;
            if(WaitForSingleObject(pi.hProcess,20000)!=WAIT_OBJECT_0)return 105;
            DWORD code;GetExitCodeProcess(pi.hProcess,&code);
            CloseHandle(pi.hProcess);CloseHandle(pi.hThread);
            if(code){fprintf(stderr,"child failed %lu\n",code);return 106;}
            if(keyed)CHECK(mutex->AcquireSync(2,2000));
            CHECK(verify(0xff800080));
            if(keyed)CHECK(mutex->ReleaseSync(0));
            printf("PASS %s keyed=%d two-process round trip %ux%u\n",nt?"NT":"legacy",keyed,w,h);
        }
        if(nt)CloseHandle(handle);
    }
}
