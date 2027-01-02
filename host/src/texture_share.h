#pragma once
#include <condition_variable>
#include <mutex>
#include <bcrypt.h>
#pragma comment(lib,"bcrypt.lib")

// One trusted VM per loopback-only preview renderer. A guest token is never a
// host HANDLE. An allocation lives until the last imported VkImage retires.
namespace vshare {
struct Resource {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    vdv::ShareDesc desc{};
    HANDLE kmt=nullptr; // non-owning, retained by texture
    HANDLE opaque=nullptr;
    uint32_t memoryType=0, flags=0, usage=0;
    VkDeviceSize size=0;
    ~Resource(){if(opaque)CloseHandle(opaque);}
    std::mutex lock;
    std::condition_variable cv;
    uint64_t key=0;
    void* owner=nullptr;
    bool abandoned=false;
};
struct Binding {
    std::shared_ptr<Resource> shared;
    VkDevice dev{};
    VkDeviceMemory mem{};
    ~Binding(){
        if(mem)vkFreeMemory(dev,mem,nullptr);
        if(shared){
            std::lock_guard<std::mutex> l(shared->lock);
            if(shared->owner==this){
                shared->owner=nullptr;
                shared->abandoned=true;
                shared->cv.notify_all();
            }
        }
    }
};
inline std::mutex directoryLock;
inline std::unordered_map<uint32_t,std::weak_ptr<Resource>> directory;

inline std::shared_ptr<Resource> find(uint32_t id){
    std::lock_guard<std::mutex> l(directoryLock);
    auto i=directory.find(id);
    return i==directory.end()?nullptr:i->second.lock();
}
inline uint32_t publish(const std::shared_ptr<Resource>& res){
    std::lock_guard<std::mutex> l(directoryLock);
    for(auto i=directory.begin();i!=directory.end();){
        if(i->second.expired()) i=directory.erase(i);else ++i;
    }
    if(directory.size()>=1024)return 0;
    for(int i=0;i<16;i++){
        unsigned int id=0;
        if(BCryptGenRandom(nullptr,reinterpret_cast<PUCHAR>(&id),sizeof(id),BCRYPT_USE_SYSTEM_PREFERRED_RNG))return 0;
        id=(id&0x3fffffffu)|0x40000000u;
        if(directory.emplace(id,res).second)return id;
    }
    return 0;
}
inline VkFormat format(uint32_t f){
    switch(f){
    case DXGI_FORMAT_R8G8B8A8_UNORM:return VK_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM:return VK_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:return VK_FORMAT_R8G8B8A8_SRGB;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:return VK_FORMAT_B8G8R8A8_SRGB;
    case DXGI_FORMAT_NV12:return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    case DXGI_FORMAT_P010:return VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    default:return VK_FORMAT_UNDEFINED;
    }
}

inline HRESULT importTexture(VulkanContext& vk, VkImageCreateInfo c,
                             const std::shared_ptr<Binding>& b,VkImage& image){
    auto propsFn=(PFN_vkGetMemoryWin32HandlePropertiesKHR)vkGetDeviceProcAddr(vk.device,"vkGetMemoryWin32HandlePropertiesKHR");
    if(!propsFn)return E_NOTIMPL;
    constexpr auto type=VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT;
    VkPhysicalDeviceExternalImageFormatInfo ex{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,nullptr,type};
    VkPhysicalDeviceImageFormatInfo2 fq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,&ex,c.format,c.imageType,c.tiling,c.usage,c.flags};
    VkExternalImageFormatProperties ext{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 fp{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,&ext};
    if(vkGetPhysicalDeviceImageFormatProperties2(vk.physicalDevice,&fq,&fp) ||
       !(ext.externalMemoryProperties.externalMemoryFeatures&VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))return E_NOTIMPL;
    VkMemoryWin32HandlePropertiesKHR bits{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    if(propsFn(vk.device,type,b->shared->kmt,&bits))return E_FAIL;
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,nullptr,type};
    c.pNext=&external;
    if(vkCreateImage(vk.device,&c,nullptr,&image))return E_FAIL;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(vk.device,image,&req);
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,nullptr,image};
    VkImportMemoryWin32HandleInfoKHR importInfo{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,&ded,type,b->shared->kmt};
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,&importInfo,req.size};
    uint32_t allowed=bits.memoryTypeBits&req.memoryTypeBits;
    while(allowed && !(allowed&1)){allowed>>=1;alloc.memoryTypeIndex++;}
    if(!allowed || vkAllocateMemory(vk.device,&alloc,nullptr,&b->mem) ||
        vkBindImageMemory(vk.device,image,b->mem,0)){
        vkDestroyImage(vk.device,image,nullptr);image={};
        return E_FAIL;
    }
    return S_OK;
}
inline HRESULT promote(VulkanContext& vk,VnDecoder& vn,ID3D11Device* dev,
                       const vdv::Share& q,vdv::Result& result){
    auto it=vn.freshImages.find(q.image);
    if(it==vn.freshImages.end() || getenv("VBOXGPU_DISABLE_INTEROP"))return E_NOTIMPL;
    auto c=it->second;
    const auto& d=q.desc;
    bool share=d.misc&(D3D11_RESOURCE_MISC_SHARED|D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
    if(c.mipLevels!=1 || !share || c.extent.width!=d.width || c.extent.height!=d.height ||
       c.arrayLayers!=d.layers || c.format!=format(d.format) || d.layers!=1 ||
       !d.width || !d.height || d.width>8192 || d.height>8192 ||
       uint64_t(d.layers)*d.width*d.height>(256u<<20))return E_INVALIDARG;
    auto b=std::make_shared<Binding>();
    b->dev=vk.device;
    if(q.h.id){
        b->shared=find(q.h.id);
        if(!b->shared || memcmp(&d,&b->shared->desc,sizeof(d)))return E_INVALIDARG;
    } else {
        auto s=b->shared=std::make_shared<Resource>();
        s->desc=d;
    }
    // Use Vulkan-native handles between renderer sessions. Do not import a
    // D3D11 render target with incompatible tiling or implicit compression.
    constexpr auto type=VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    auto fn=(PFN_vkGetMemoryWin32HandleKHR)vkGetDeviceProcAddr(vk.device,"vkGetMemoryWin32HandleKHR");
    if(!fn)return E_NOTIMPL;
    auto& s=*b->shared;
    if(q.h.id && (c.usage!=s.usage || c.flags!=s.flags))return E_INVALIDARG;
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,nullptr,type};
    c.pNext=&external;
    VkImage image{};
    if(vkCreateImage(vk.device,&c,nullptr,&image))return E_FAIL;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(vk.device,image,&req);
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,nullptr,image};
    VkImportMemoryWin32HandleInfoKHR in{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,&ded,type,s.opaque};
    VkExportMemoryAllocateInfo out{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,&ded,type};
    if(!q.h.id){
        s.flags=c.flags;s.usage=c.usage;s.size=req.size;
        while(s.memoryType<32 && !(req.memoryTypeBits&(1u<<s.memoryType)))++s.memoryType;
    }
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,nullptr,s.size,s.memoryType};
    alloc.pNext=q.h.id?(void*)&in:(void*)&out;
    if(s.memoryType>=32 || !(req.memoryTypeBits&(1u<<s.memoryType)) || req.size!=s.size ||
       vkAllocateMemory(vk.device,&alloc,nullptr,&b->mem) || vkBindImageMemory(vk.device,image,b->mem,0)){
        vkDestroyImage(vk.device,image,nullptr);return E_FAIL;
    }
    if(!q.h.id){
        VkMemoryGetWin32HandleInfoKHR hi{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR,nullptr,b->mem,type};
        if(fn(vk.device,&hi,&s.opaque)){
            vkDestroyImage(vk.device,image,nullptr);return E_FAIL;
        }
    }
    if(!vn.promoteImage(q.image,image,b)){
        vkDestroyImage(vk.device,image,nullptr);return E_FAIL;
    }
    result.value=q.h.id;
    if(!q.h.id && share)result.value=publish(b->shared);
    if(share && !result.value)return E_OUTOFMEMORY;
    if(vn.traceShares && vn.traceCount<256){
        ++vn.traceCount;
        fprintf(stderr,"[Share] %s img=%llu token=%u size=%ux%u fmt=%u\n",
                q.h.id?"import":"export",q.image,result.value,d.width,d.height,d.format);
    }
    static std::atomic<unsigned> seen{0};
    if(seen++<30)
        fprintf(stderr,"[Interop] %s %ux%ux%u fmt=%u bind=%x misc=%x\n",q.h.id?"open":"export",
            d.width,d.height,d.layers,d.format,d.bind,d.misc);
    return S_OK;
}
inline HRESULT run(VulkanContext& vk,VnDecoder& vn,ID3D11Device* dev,const vdv::Share& q,vdv::Result& result){
    if(q.h.op==vdv::drain)return vkQueueWaitIdle(vk.graphicsQueue)==VK_SUCCESS?S_OK:E_FAIL;
    if(q.h.op==vdv::promote)return promote(vk,vn,dev,q,result);
    auto s=find(q.h.id);
    if(!s)return E_INVALIDARG;
    if(q.h.op==vdv::describe){
        memcpy(result.data,&s->desc,sizeof(s->desc));
        return S_OK;
    }
    auto i=vn.externalOwners.find(q.image);
    if(i==vn.externalOwners.end() || !(s->desc.misc&D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX))return E_INVALIDARG;
    auto b=static_cast<Binding*>(i->second.get());
    if(b->shared!=s)return E_INVALIDARG;
    std::unique_lock<std::mutex> lock(s->lock);
    if(q.h.op==vdv::acquire){
        bool ready=s->cv.wait_for(lock,std::chrono::milliseconds((std::min)(q.timeout,500u)),
            [&]{return s->abandoned || (!s->owner && s->key==q.key);});
        if(!ready)return WAIT_TIMEOUT;
        if(s->abandoned)return WAIT_ABANDONED;
        s->owner=b;
        return S_OK;
    }
    if(q.h.op!=vdv::release || s->owner!=b)return DXGI_ERROR_INVALID_CALL;
    if(vkQueueWaitIdle(vk.graphicsQueue))return E_FAIL;
    s->owner=nullptr;
    s->key=q.key;
    lock.unlock();
    s->cv.notify_all();
    return S_OK;
}
}
