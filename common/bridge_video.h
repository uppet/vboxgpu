#pragma once
#include <cstdint>

// VDV1, an optional request on the same ordered connection as Vulkan commands.
// No process pointers, device handles, keys or encrypted video on the wire.
// The D3D11 structures below contain only GUIDs and fixed-size integers.
namespace vdv {
constexpr uint32_t hello=0x34504756; // VPG4, optional video session
// The old single-window sentinel remains in the low word. VPG4 adds
// the owning swapchain so two live windows never alias back buffers.
constexpr uint64_t swapImage(uint64_t chain, uint32_t index) {
    return (chain << 32) | (0xfff00000u + index);
}
constexpr uint32_t packedBatch=0x315A4256; // VBZ1, compressed Vulkan commands only
constexpr uint32_t tag=0x31564456, reply=0x31524456;
constexpr uint32_t maxPacket=9u<<20, maxLayers=64;
enum Op : uint32_t { profiles=1, config, create, frame, destroy, promote, describe, acquire, release, drain };
struct Header { uint32_t magic=tag, serial=0, op=0, id=0; };
struct ShareDesc { uint32_t width,height,layers,format,bind,misc; };
struct Share {
    Header h;
    ShareDesc desc{};
    uint64_t image=0,key=0;
    uint32_t timeout=0,reserved=0;
};
static_assert(sizeof(Share)==64);
struct Result {
    uint32_t magic=reply, serial=0;
    int32_t status=int32_t(0x80004005u);
    uint32_t value=0;
    uint8_t data[100]={};
};
static_assert(sizeof(Result)==116 && sizeof(Header)==16);
#ifdef VDV_D3D11
struct Packet {
    Header h;
    D3D11_VIDEO_DECODER_DESC desc{};
    D3D11_VIDEO_DECODER_CONFIG cfg{};
    uint64_t image=0;
    uint32_t width=0,height=0;
    uint32_t layers=0, slice=0, layout=0, count=0;
    struct Entry { uint32_t type, size, blocks; } entries[4]={};
};
static_assert(sizeof(Packet)==224 && sizeof(D3D11_VIDEO_DECODER_CONFIG)==100);
constexpr GUID codecs[]={
  {0x1b81be68,0xa0c7,0x11d3,{0xb9,0x84,0x00,0xc0,0x4f,0x2e,0x73,0xc5}},
  {0x5b11d51b,0x2f4c,0x4452,{0xbc,0xc3,0x09,0xf2,0xa1,0x16,0x0c,0xc0}},
  {0x107af0e0,0xef1a,0x4d19,{0xab,0xa8,0x67,0xa1,0x63,0x07,0x3d,0x13}}
};
inline int codec(const GUID& g) {
    for (int i=0;i<3;i++) if (g==codecs[i]) return i;
    return -1;
}
inline uint32_t limit(uint32_t type) {
    switch(type) {
        case 0: case 4: return 16384;
        case 5: return 512*1024;
        case 6: return 8*1024*1024;
        default:return 0;
    }
}
#endif
}
