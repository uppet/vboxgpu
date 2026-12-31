#pragma once
#include <cstdint>

// Fixed-width, little-endian records shared by Win32/Win64.
// A framed hello precedes command batches and is excluded from replay files.
namespace bridge {
constexpr uint32_t maxBatchBytes = 256u << 20;
constexpr uint32_t hello = 0x32475056; // VPG2: standalone image queries
constexpr uint32_t alloc = 0x31435056; // VPC1
constexpr uint32_t queryImage = 0x32495156;
// Optional tail of BRIDGE_QueuePresent. No platform handles cross the VM.
// Zero dimensions request ordinary guest presentation.
struct OverlayRect {
    int32_t x, y;
    uint32_t width, height, desktopWidth, desktopHeight;
};
static_assert(sizeof(OverlayRect) == 24);
// Only append the client-relative hotspot for a visible standard arrow.
// Older rect-only captures and hidden cursors have no extra payload.
struct OverlayFrame {
    OverlayRect rect{};
    int32_t arrowX = -1, arrowY = -1;
    bool hasArrow() const {
        return uint32_t(arrowX) < rect.width && uint32_t(arrowY) < rect.height;
    }
};
static_assert(sizeof(OverlayFrame) == 32);
struct ImageQuery {
    uint32_t magic, serial;
    uint32_t type, format, width, height, depth, levels, layers, samples, tiling, usage, flags;
};
struct ImageReply {
    uint32_t magic, serial;
    uint64_t size, alignment;
    uint32_t types;
    int32_t result;
};
static_assert(sizeof(ImageQuery) == 52 && sizeof(ImageReply) == 32);
struct Adapter {
    uint32_t protocol, vendor, device, type, driverVersion, driverId, apiVersion;
    char name[256];
    // VkFormat 124..130, one VkFormatProperties per depth/stencil format.
    uint32_t depthFeatures[7][3];
};
static_assert(sizeof(Adapter) == 368);
struct Allocation {
    uint32_t magic;
    int32_t result;
    uint64_t firstSet;
};
static_assert(sizeof(Allocation) == 16);
}
