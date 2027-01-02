#pragma once
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <memory>
#define VDV_D3D11
#include "../../common/bridge_video.h"
#include "texture_share.h"

// All D3D state belongs to the live session worker. D3D11 retains the DPB.
// Only the completed output slice travels through a host-local staging copy.
class VideoSession {
    template<class T> using Ptr=Microsoft::WRL::ComPtr<T>;
    struct Decoder {
        D3D11_VIDEO_DECODER_DESC desc{};
        Ptr<ID3D11VideoDecoder> dec;
        Ptr<ID3D11Texture2D> dpb,stage;
        Ptr<ID3D11VideoDecoderOutputView> views[vdv::maxLayers];
        VkImage sharedImage{};
        std::shared_ptr<vshare::Binding> binding;
        ~Decoder(){
            if(sharedImage)vkDestroyImage(binding->dev,sharedImage,nullptr);
        }
        uint32_t layers=0,width=0,height=0,frames=0;
    };
    VulkanContext& vk;
    VnDecoder& vn;
    Ptr<ID3D11Device> device;
    Ptr<ID3D11DeviceContext> ctx;
    Ptr<ID3D11Query> complete;
    Ptr<ID3D11VideoDevice> video;
    Ptr<ID3D11VideoContext> vc;
    std::unordered_map<uint32_t,std::unique_ptr<Decoder>> streams;
    uint32_t next=0,mask=0;
    VkCommandPool pool{};
    // D3D signals odd values after the copy, Vulkan signals even values
    // after reading it. Keep command buffers alive until their own completion.
    static constexpr unsigned depth=3;
    VkCommandBuffer commands[depth]{};
    Ptr<ID3D11DeviceContext4> context4;
    Ptr<ID3D11Fence> sharedFence;
    VkSemaphore timeline{};
    uint64_t submitted=0;
    bool triedFence=false;
    bool initFence(){
        if(triedFence)return timeline!=VK_NULL_HANDLE;
        triedFence=true;
        if(getenv("VBOXGPU_VIDEO_SYNC"))return false;
        auto importFn=(PFN_vkImportSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(
            vk.device,"vkImportSemaphoreWin32HandleKHR");
        Ptr<ID3D11Device5> d5;
        if(!importFn || FAILED(device.As(&d5)) || FAILED(ctx.As(&context4)))return false;
        constexpr auto kind=VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType=VK_SEMAPHORE_TYPE_TIMELINE;
        VkPhysicalDeviceExternalSemaphoreInfo query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,&type,kind};
        VkExternalSemaphoreProperties props{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
        vkGetPhysicalDeviceExternalSemaphoreProperties(vk.physicalDevice,&query,&props);
        if(!(props.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT))return false;
        if(FAILED(d5->CreateFence(0,D3D11_FENCE_FLAG_SHARED,IID_PPV_ARGS(&sharedFence))))return false;
        HANDLE h{};
        if(FAILED(sharedFence->CreateSharedHandle(nullptr,GENERIC_ALL,nullptr,&h)))return false;
        VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,&type};
        VkSemaphore sem{};
        VkResult vr=vkCreateSemaphore(vk.device,&ci,nullptr,&sem);
        if(!vr){
            VkImportSemaphoreWin32HandleInfoKHR in{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
            in.semaphore=sem;in.handleType=kind;in.handle=h;
            vr=importFn(vk.device,&in);
        }
        CloseHandle(h);
        if(vr){if(sem)vkDestroySemaphore(vk.device,sem,nullptr);return false;}
        timeline=sem;
        fprintf(stderr,"[Video] D3D11/Vulkan shared timeline, %u command slots\n",depth);
        return true;
    }
    bool completed(uint64_t value){
        if(!value)return true;
        uint64_t current=0;
        if(!vkGetSemaphoreCounterValue(vk.device,timeline,&current) && current>=value)return true;
        VkSemaphoreWaitInfo w{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        w.semaphoreCount=1;w.pSemaphores=&timeline;w.pValues=&value;
        return vkWaitSemaphores(vk.device,&w,2000000000ull)==VK_SUCCESS;
    }
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    void* mapped=nullptr;
    size_t capacity=0;
    HRESULT init() {
        if(vc) return S_OK;
        if(!getenv("VBOXGPU_LOOPBACK_ONLY") || !getenv("VBOXGPU_VIDEO"))return E_NOTIMPL;
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&id};
        vkGetPhysicalDeviceProperties2(vk.physicalDevice,&p);
        if(!id.deviceLUIDValid)return E_FAIL;
        Ptr<IDXGIFactory1> factory;
        if(FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))return E_FAIL;
        for(UINT i=0;;i++) {
            Ptr<IDXGIAdapter1> a;
            if(FAILED(factory->EnumAdapters1(i,&a)))return E_FAIL;
            DXGI_ADAPTER_DESC1 info{};
            if(FAILED(a->GetDesc1(&info)) || (info.Flags&DXGI_ADAPTER_FLAG_SOFTWARE) ||
               memcmp(&info.AdapterLuid,id.deviceLUID,8))continue;
            HRESULT hr=D3D11CreateDevice(a.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                nullptr,0,D3D11_SDK_VERSION,device.ReleaseAndGetAddressOf(),nullptr,ctx.ReleaseAndGetAddressOf());
            if(FAILED(hr)||FAILED(device.As(&video))||FAILED(ctx.As(&vc)))return E_FAIL;
            for(UINT j=0;j<video->GetVideoDecoderProfileCount();j++){
                GUID guid{};
                if(FAILED(video->GetVideoDecoderProfile(j,&guid)))continue;
                int c=vdv::codec(guid);
                BOOL ok=FALSE;
                if(c>=0 && SUCCEEDED(video->CheckVideoDecoderFormat(&guid,c==2?DXGI_FORMAT_P010:DXGI_FORMAT_NV12,&ok)) && ok)
                    mask|=1u<<c;
            }
            fprintf(stderr,"[Video] hardware %04x:%04x profiles=%x (AVC=1 HEVC=2 Main10=4)\n",info.VendorId,info.DeviceId,mask);
            return S_OK;
        }
    }
    HRESULT negotiate(const vdv::Packet& q,vdv::Result& out) {
        auto& d=q.desc;
        int c=vdv::codec(d.Guid);
        if(c<0 || !(mask&(1u<<c)) || d.OutputFormat!=(c==2?DXGI_FORMAT_P010:DXGI_FORMAT_NV12) ||
            d.SampleWidth<16 || d.SampleHeight<16 || (d.SampleWidth|d.SampleHeight)&1 ||
            d.SampleWidth>4096 || d.SampleHeight>2304)return E_INVALIDARG;
        UINT n=0;
        HRESULT hr=video->GetVideoDecoderConfigCount(&d,&n);
        if(FAILED(hr))return hr;
        static constexpr GUID clear={0x1b81bed0,0xa0c7,0x11d3,{0xb9,0x84,0x00,0xc0,0x4f,0x2e,0x73,0xc5}};
        for(UINT i=0;i<n;i++) {
            D3D11_VIDEO_DECODER_CONFIG cfg{};
            if(FAILED(video->GetVideoDecoderConfig(&d,i,&cfg)) || cfg.guidConfigBitstreamEncryption!=clear ||
               cfg.ConfigBitstreamRaw!=(c==0?2u:1u))continue;
            if(q.h.op==vdv::config){
                memcpy(out.data,&cfg,sizeof(cfg)); out.value=1;return S_OK;
            }
            if(memcmp(&q.cfg,&cfg,sizeof(cfg)))continue;
            if(streams.size()>=4)return E_OUTOFMEMORY;
            auto s=std::make_unique<Decoder>();s->desc=d;
            hr=video->CreateVideoDecoder(&d,&cfg,&s->dec);
            if(FAILED(hr))return hr;
            out.value=++next;
            fprintf(stderr,"[Video] create id=%u codec=%d %ux%u fmt=%u raw=%u\n",next,c,d.SampleWidth,d.SampleHeight,d.OutputFormat,cfg.ConfigBitstreamRaw);
            streams.emplace(next,std::move(s));
            return S_OK;
        }
        return q.h.op==vdv::config?S_OK:E_INVALIDARG;
    }
    HRESULT surfaces(Decoder& s,UINT layers,UINT w,UINT h) {
        if(s.layers)return s.layers==layers && w==s.width && h==s.height?S_OK:E_INVALIDARG;
        auto& d=s.desc;
        D3D11_TEXTURE2D_DESC td{};
        td.Width=w;td.Height=h;td.MipLevels=1;
        td.ArraySize=layers;td.Format=d.OutputFormat;td.SampleDesc.Count=1;
        td.BindFlags=D3D11_BIND_DECODER;
        HRESULT hr=device->CreateTexture2D(&td,nullptr,s.dpb.ReleaseAndGetAddressOf());
        if(FAILED(hr))return hr;
        for(UINT i=0;i<layers;i++) {
            D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC v{};
            v.DecodeProfile=d.Guid;v.ViewDimension=D3D11_VDOV_DIMENSION_TEXTURE2D;v.Texture2D.ArraySlice=i;
            hr=video->CreateVideoDecoderOutputView(s.dpb.Get(),&v,s.views[i].ReleaseAndGetAddressOf());
            if(FAILED(hr))return hr;
        }
        td.ArraySize=1;td.BindFlags=0;td.Usage=D3D11_USAGE_STAGING;td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        if(!getenv("VBOXGPU_DISABLE_INTEROP") && shareFrame(s,w,h)){
            fprintf(stderr,"[Interop] shared D3D11/Vulkan GPU surface %ux%u fmt=%u\n",w,h,td.Format);
        }else hr=device->CreateTexture2D(&td,nullptr,s.stage.ReleaseAndGetAddressOf());
        if(SUCCEEDED(hr)){s.layers=layers;s.width=w;s.height=h;}
        return hr;
    }
    // Never expose a multi-layer decoder allocation to Vulkan. The driver
    // can report a successful import while exporting only the first layer.
    bool shareFrame(Decoder& s,UINT w,UINT h) {
        auto b=std::make_shared<vshare::Binding>();
        b->dev=vk.device;
        b->shared=std::make_shared<vshare::Resource>();
        D3D11_TEXTURE2D_DESC td{};
        td.Width=w;td.Height=h;td.Format=s.desc.OutputFormat;td.ArraySize=1;
        td.MipLevels=1;td.SampleDesc.Count=1;td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags=D3D11_RESOURCE_MISC_SHARED;
        Ptr<IDXGIResource> res;
        D3D11_QUERY_DESC event{D3D11_QUERY_EVENT,0};
        if(FAILED(device->CreateTexture2D(&td,nullptr,&b->shared->texture)) ||
            FAILED(b->shared->texture.As(&res)) || FAILED(res->GetSharedHandle(&b->shared->kmt)) ||
            (!complete && FAILED(device->CreateQuery(&event,&complete))))return false;
        VkImageCreateInfo c{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        c.imageType=VK_IMAGE_TYPE_2D;c.mipLevels=c.arrayLayers=1;
        c.samples=VK_SAMPLE_COUNT_1_BIT;c.extent={w,h,1};c.format=vshare::format(td.Format);
        c.usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if(FAILED(vshare::importTexture(vk,c,b,s.sharedImage)))return false;
        s.binding=b;
        s.stage=b->shared->texture;
        return true;
    }
    void releaseTransfer() {
        if(!completed(submitted))vkDeviceWaitIdle(vk.device);
        if(mapped)vkUnmapMemory(vk.device,memory);
        if(buffer)vkDestroyBuffer(vk.device,buffer,nullptr);
        if(memory)vkFreeMemory(vk.device,memory,nullptr);
        if(pool)vkDestroyCommandPool(vk.device,pool,nullptr);
        mapped=nullptr;memory={};buffer={};pool={};capacity=0;
    }
    bool prepare(size_t bytes) {
        if(pool && bytes<=capacity)return true;
        releaseTransfer();
        VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pc.queueFamilyIndex=vk.graphicsFamily;
        pc.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if(vkCreateCommandPool(vk.device,&pc,nullptr,&pool))return false;
        VkCommandBufferAllocateInfo ac{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ac.commandBufferCount=depth;ac.commandPool=pool;
        if(vkAllocateCommandBuffers(vk.device,&ac,commands)){
            vkDestroyCommandPool(vk.device,pool,nullptr);pool={};return false;
        }
        if(!bytes)return true;
        VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bc.size=bytes;bc.usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if(vkCreateBuffer(vk.device,&bc,nullptr,&buffer))return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(vk.device,buffer,&req);
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(vk.physicalDevice,&props);
        constexpr auto wanted=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        for(UINT i=0;i<props.memoryTypeCount;i++) {
            if(!(req.memoryTypeBits&(1u<<i)) || (props.memoryTypes[i].propertyFlags&wanted)!=wanted)continue;
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize=req.size;ai.memoryTypeIndex=i;
            if(vkAllocateMemory(vk.device,&ai,nullptr,&memory) || vkBindBufferMemory(vk.device,buffer,memory,0)
                || vkMapMemory(vk.device,memory,0,bytes,0,&mapped))return false;
            capacity=bytes;return true;
        }
        return false;
    }
    HRESULT transfer(Decoder& s,const vdv::Packet& q,VkImage dst) {
        const UINT w=s.width,h=s.height;
        UINT pitch=w*(s.desc.OutputFormat==DXGI_FORMAT_NV12?1:2);
        const bool async=s.sharedImage && initFence();
        if(!prepare(s.sharedImage?0:pitch*h*3/2))return E_OUTOFMEMORY;
        const uint64_t ready=submitted+1, doneValue=submitted+2;
        if(!async && !completed(submitted))return E_FAIL;
        if(async && submitted>=2*depth && !completed(doneValue-2*depth))return E_FAIL;
        auto cb=commands[(submitted/2)%depth];
        if(async && submitted && FAILED(context4->Wait(sharedFence.Get(),submitted)))return E_FAIL;
        ctx->CopySubresourceRegion(s.stage.Get(),0,0,0,0,s.dpb.Get(),q.slice,nullptr);
        if(async){
            if(FAILED(context4->Signal(sharedFence.Get(),ready)))return E_FAIL;
            ctx->Flush();
        }else if(s.sharedImage){
            ctx->End(complete.Get());
            ctx->Flush();
            auto limit=GetTickCount64()+2000;
            HRESULT done;
            while((done=ctx->GetData(complete.Get(),nullptr,0,D3D11_ASYNC_GETDATA_DONOTFLUSH))==S_FALSE){
                if(GetTickCount64()>=limit)return E_FAIL;
                SwitchToThread();
            }
            if(FAILED(done))return done;
        }else{
            D3D11_MAPPED_SUBRESOURCE m{};
            HRESULT hr=ctx->Map(s.stage.Get(),0,D3D11_MAP_READ,0,&m);
            if(FAILED(hr))return hr;
            if(m.RowPitch>=pitch)for(UINT i=0;i<h*3/2;i++)
                memcpy((uint8_t*)mapped+i*pitch,(uint8_t*)m.pData+i*m.RowPitch,pitch);
            ctx->Unmap(s.stage.Get(),0);
            if(m.RowPitch<pitch)return E_FAIL;
        }
        VkCommandBufferBeginInfo start{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        start.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if(vkResetCommandBuffer(cb,0) || vkBeginCommandBuffer(cb,&start))return E_FAIL;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        b.image=dst;b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,q.slice,1};
        b.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;b.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&b);
        if(s.sharedImage){
            VkImageMemoryBarrier src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            src.image=s.sharedImage;
            src.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
            src.oldLayout=src.newLayout=VK_IMAGE_LAYOUT_GENERAL;
            src.srcQueueFamilyIndex=VK_QUEUE_FAMILY_EXTERNAL;
            src.dstQueueFamilyIndex=vk.graphicsFamily;
            src.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
            vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&src);
            VkImageCopy copy[2]{};
            for(UINT i=0;i<2;i++){
                auto aspect=VkImageAspectFlags(i?VK_IMAGE_ASPECT_PLANE_1_BIT:VK_IMAGE_ASPECT_PLANE_0_BIT);
                copy[i].srcSubresource={aspect,0,0,1};copy[i].dstSubresource={aspect,0,q.slice,1};
                copy[i].extent={w>>i,h>>i,1};
            }
            vkCmdCopyImage(cb,s.sharedImage,VK_IMAGE_LAYOUT_GENERAL,dst,b.newLayout,2,copy);
            std::swap(src.srcQueueFamilyIndex,src.dstQueueFamilyIndex);
            std::swap(src.srcAccessMask,src.dstAccessMask);
            vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,0,nullptr,0,nullptr,1,&src);
        }else{
            VkBufferImageCopy regions[2]{};
            for(UINT i=0;i<2;i++){
                auto& r=regions[i];r.bufferOffset=i*pitch*h;
                r.imageSubresource={VkImageAspectFlags(i?VK_IMAGE_ASPECT_PLANE_1_BIT:VK_IMAGE_ASPECT_PLANE_0_BIT),0,q.slice,1};
                r.imageExtent={w>>i,h>>i,1};
            }
            vkCmdCopyBufferToImage(cb,buffer,dst,b.newLayout,2,regions);
        }
        b.oldLayout=b.newLayout;b.newLayout=VkImageLayout(q.layout);
        b.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;b.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&b);
        VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};sub.commandBufferCount=1;sub.pCommandBuffers=&cb;
        VkTimelineSemaphoreSubmitInfo values{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        const VkPipelineStageFlags stage=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        if(async){
            values.waitSemaphoreValueCount=values.signalSemaphoreValueCount=1;
            values.pWaitSemaphoreValues=&ready;values.pSignalSemaphoreValues=&doneValue;
            sub.pNext=&values;sub.pWaitDstStageMask=&stage;
            sub.waitSemaphoreCount=sub.signalSemaphoreCount=1;
            sub.pWaitSemaphores=sub.pSignalSemaphores=&timeline;
        }
        if(vkEndCommandBuffer(cb)||vkQueueSubmit(vk.graphicsQueue,1,&sub,VK_NULL_HANDLE))return E_FAIL;
        if(async)submitted=doneValue;
        else if(vkQueueWaitIdle(vk.graphicsQueue))return E_FAIL;
        return S_OK;
    }
    HRESULT decode(Decoder& s,const vdv::Packet& q,const uint8_t* data,size_t len) {
        if(q.slice>=q.layers || q.layers>vdv::maxLayers || q.count>4 ||
           (q.layout!=VK_IMAGE_LAYOUT_GENERAL && q.layout!=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
            q.layout!=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && q.layout!=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL))return E_INVALIDARG;
        // FFmpeg pads HEVC allocation dimensions up to 128-pixel boundaries.
        if(q.width-s.desc.SampleWidth>=128 || q.height-s.desc.SampleHeight>=128 ||
           ((q.width|q.height)&1) || uint64_t(q.layers)*q.width*q.height*
              (s.desc.OutputFormat==DXGI_FORMAT_NV12?3:6) > (uint64_t(2)<<30))return E_INVALIDARG;
        VkImage dst=vn.videoTarget(q.image,q.width,q.height,q.layers,
            s.desc.OutputFormat==DXGI_FORMAT_NV12?VK_FORMAT_G8_B8R8_2PLANE_420_UNORM:VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16);
        if(!dst)return E_INVALIDARG;
        uint32_t seen=0;size_t sum=0;
        for(UINT i=0;i<q.count;i++){
            auto e=q.entries[i];
            if(!e.size || e.size>vdv::limit(e.type) || (seen&(1u<<e.type)))return E_INVALIDARG;
            seen|=1u<<e.type;sum+=e.size;
        }
        if(sum!=len || (seen&0x61)!=0x61)return E_INVALIDARG;
        HRESULT hr=surfaces(s,q.layers,q.width,q.height);
        if(FAILED(hr))return hr;
        auto dec=s.dec.Get();
        for(int i=0;i<50;i++){
            hr=vc->DecoderBeginFrame(dec,s.views[q.slice].Get(),0,nullptr);
            if(hr!=E_PENDING && hr!=HRESULT(0x8876021c))break;
            Sleep(1);
        }
        if(FAILED(hr))return hr;
        D3D11_VIDEO_DECODER_BUFFER_DESC buf[4]{};
        for(UINT i=0;i<q.count;i++) {
            auto e=q.entries[i];void* ptr=nullptr;UINT bytes=0;
            auto t=D3D11_VIDEO_DECODER_BUFFER_TYPE(e.type);
            hr=vc->GetDecoderBuffer(dec,t,&bytes,&ptr);
            if(FAILED(hr))break;
            if(ptr && bytes>=e.size)memcpy(ptr,data,e.size);
            hr=vc->ReleaseDecoderBuffer(dec,t);
            if(!ptr || bytes<e.size)hr=E_INVALIDARG;
            if(FAILED(hr))break;
            buf[i].BufferType=t;buf[i].DataSize=e.size;buf[i].NumMBsInBuffer=e.blocks;
            data+=e.size;
        }
        if(SUCCEEDED(hr))hr=vc->SubmitDecoderBuffers(dec,q.count,buf);
        HRESULT end=vc->DecoderEndFrame(dec);
        if(FAILED(hr))return hr;
        if(FAILED(end))return end;
        hr=transfer(s,q,dst);
        if(SUCCEEDED(hr) && (++s.frames<=3 || s.frames%60==0)){
            fprintf(stderr,"[Video] decoded id=%u frame=%u slice=%u image=%llu bytes=%zu gpuShare=%u timeline=%u\n",
                q.h.id,s.frames,q.slice,(unsigned long long)q.image,len,unsigned(s.sharedImage!=VK_NULL_HANDLE),unsigned(s.sharedImage && timeline));
        }
        return hr;
    }
public:
    VideoSession(VulkanContext& v,VnDecoder& n):vk(v),vn(n){}
    void close(){
        releaseTransfer();
        streams.clear();
        if(timeline)vkDestroySemaphore(vk.device,timeline,nullptr);
        timeline={};
    }
    HRESULT run(const uint8_t* data,size_t n,vdv::Result& out) {
        if(n==sizeof(vdv::Share)){
            vdv::Share req;
            memcpy(&req,data,n);
            out.serial=req.h.serial;
            HRESULT hr=init();
            if(FAILED(hr))return hr;
            hr=vshare::run(vk,vn,device.Get(),req,out);
            if(FAILED(hr) && req.h.op==vdv::promote)
                fprintf(stderr,"[Interop] unavailable %ux%ux%u fmt=%u bind=%x misc=%x hr=%08x\n",
                    req.desc.width,req.desc.height,req.desc.layers,req.desc.format,req.desc.bind,req.desc.misc,unsigned(hr));
            return hr;
        }
        if(n<sizeof(vdv::Packet)||n>vdv::maxPacket)return E_INVALIDARG;
        vdv::Packet q;memcpy(&q,data,sizeof(q));out.serial=q.h.serial;
        if(q.h.op!=vdv::frame && n!=sizeof(q))return E_INVALIDARG;
        HRESULT hr=init();if(FAILED(hr))return hr;
        if(q.h.op==vdv::profiles){out.value=mask;return S_OK;}
        if(q.h.op==vdv::config || q.h.op==vdv::create)return negotiate(q,out);
        if(q.h.op==vdv::destroy){
            if(!completed(submitted))return E_FAIL;
            return streams.erase(q.h.id)?S_OK:E_INVALIDARG;
        }
        auto it=streams.find(q.h.id);
        if(q.h.op!=vdv::frame || it==streams.end())return E_INVALIDARG;
        return decode(*it->second,q,data+sizeof(q),n-sizeof(q));
    }
};
