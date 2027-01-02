#pragma once
#include "../../common/bridge_protocol.h"
#include "../../common/bridge_video.h"

// VBox GPU Bridge — Vulkan ICD (Installable Client Driver)
// A proxy Vulkan driver that encodes all calls via Venus and sends to Host.
// DXVK loads this as vulkan-1.dll; no DXVK modification needed.

// Must include winsock2 before windows.h to avoid conflicts
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>

#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <cstdint>
#include <array>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <queue>
#include <atomic>
#include <chrono>

#include "../../common/venus/vn_encoder.h"
#include "../../common/transport/tcp_transport.h"
#include "shadow_pool.h"
#define VBOXGPU_TIMING_WIN32_LOG
#include "../../common/timing.h"

// Handle ID generator
class HandleAllocator {
public:
    uint64_t alloc() { return next_.fetch_add(1); }
private:
    std::atomic<uint64_t> next_{1};
};

// Global ICD state
struct IcdState {
    HandleAllocator handles;
    TcpSender transport;
    bool connected = false;
    VkDriverId remoteDriverId{};
    VkFormatProperties depthFormats[7]{};

    // Object tracking: our handle ID → opaque VkHandle for DXVK
    // We cast uint64_t IDs to Vulkan dispatchable/non-dispatchable handles
    std::mutex mutex;

    // Physical device properties (hardcoded for now, later queried from Host)
    VkPhysicalDeviceProperties physDeviceProps{};
    VkPhysicalDeviceFeatures physDeviceFeatures{};
    VkPhysicalDeviceMemoryProperties memProps{};
    std::vector<VkQueueFamilyProperties> queueFamilies;
    std::vector<VkExtensionProperties> deviceExtensions;
    std::vector<VkSurfaceFormatKHR> surfaceFormats;

    // Swapchain state
    uint32_t swapchainImageCount = 3;
    VkFormat swapchainFormat = VK_FORMAT_B8G8R8A8_SRGB;
    VkExtent2D swapchainExtent = {800, 600};

    // Surface HWND for frame display (GDI blit)
    std::atomic<HWND> presentHwnd{nullptr};
    // Flutter keeps independent windows alive in one process. Protect their
    // presentation cursors separately from command serialization.
    struct VideoWindow { HWND hwnd; VkExtent2D extent; uint32_t next = 0; int output = -1; };
    std::mutex windowMutex;
    std::unordered_map<VkSurfaceKHR, HWND> videoSurfaces;
    std::unordered_map<VkSwapchainKHR, VideoWindow> videoWindows;
    uint64_t outputChain = 0;
    std::atomic<bool> hasPresentedWindow_{false};

    // Last non-zero surface extent we reported via SurfaceCapabilitiesKHR.
    // Packed (w << 32) | h. Used as fallback when GetClientRect transiently
    // returns 0x0 during DXVK device reset / window restore. 0 = no value yet.
    std::atomic<uint64_t> lastValidExtent_{0};

    // Per-frame sync: image index returned by Host (written by recv thread)
    uint32_t currentImageIndex = 0;

    // Frame data: pixel data received from Host (written only by recv thread)
    std::vector<uint8_t> framePixels;
    uint32_t frameWidth = 0, frameHeight = 0;
    bool frameValid = false;

    // Descriptor update templates: save entries so we can interpret pData later
    struct DescriptorTemplateInfo {
        std::vector<VkDescriptorUpdateTemplateEntry> entries;
    };
    std::unordered_map<uint64_t, DescriptorTemplateInfo> descriptorTemplates;
    std::unordered_map<uint64_t, uint64_t> descriptorPoolOwners_; // pool -> logical device, under ENC_LOCK
    // DXVK-only, opt-in. The encoder lock serializes access with reset/destroy.
    struct SetBatch {
        std::vector<VkDescriptorSet> spare;
        uint32_t next = 8;
    };
    struct BatchPool {
        uint32_t capacity = 0, used = 0;
        bool exhaustedBatch = false;
        std::unordered_map<uint64_t, SetBatch> layouts;
    };
    std::unordered_map<uint64_t, BatchPool> batchPools;
    // Cross-thread diagnostic timings stored as microseconds in atomic<uint64_t>
    // so 32-bit ICD builds (PE32 for SortTheCourt/Heaven) cannot tear-read.
    std::atomic<uint64_t> lastFlushUs_{0};      // flushMappedMemory time, last QueueSubmit
    std::atomic<uint64_t> lastRoundTripUs_{0};  // recvLoop round-trip, last response
    std::atomic<uint64_t> lastDecompressUs_{0}; // LZ4 decompress, last frame
    // Per-descriptor-set last-bind tracking (diagnostic). Erased on Free/Reset/
    // DestroyPool to avoid this map becoming a new accumulation source.
    std::unordered_map<uint64_t, uint32_t> descSetLastSeen_;
    std::mutex descSetSeenMutex_;
    // Bounded async acquire: rotating index returned to DXVK. Reset on CreateSwapchain.
    uint32_t acquireNextIdx_ = 0;

    // Mapped memory tracking: guest shadow memory for host-visible regions
    struct MappedRegion {
        uint64_t memoryId;
        VkDeviceSize offset;
        VkDeviceSize size;
        void* ptr;
        bool dirty;  // set true after unmap or explicit flush
    };
    std::vector<MappedRegion> mappedRegions;
    // timed_mutex so flushMappedMemory can try_lock_for and dump current owner
    // when blocked too long (deadlock diagnostic).
    std::timed_mutex mappedMutex;
    // Owner tracking for mappedMutex. Updated immediately after acquire and
    // before release at every lock site. Read by flushMappedMemory's timeout
    // path to identify who is blocking us.
    std::atomic<uint32_t> mappedMutexOwnerTid_{0};
    std::atomic<int> mappedMutexOwnerSite_{0}; // 0=none; see MappedSite enum in .cpp

    // Shadow memory per VkDeviceMemory: memory_id → {ptr, size}
    // Allocated with MEM_WRITE_WATCH for kernel-level dirty page tracking.
    struct MemoryShadow {
        void* ptr;
        VkDeviceSize size;
    };
    std::unordered_map<uint64_t, MemoryShadow> memoryShadows;

    // Pooled shadow memory: single large VirtualAlloc for all HOST_VISIBLE shadows.
    // Reduces VA fragmentation and enables single-call GetWriteWatch per flush.
    ShadowPool shadowPool;

    // ImageView → Image mapping (to detect swapchain targets in BeginRendering)
    std::unordered_map<uint64_t, uint64_t> imageViewToImage;

    // Image format tracking: image handle → VkFormat (needed for correct bpp in CopyBufferToImage)
    std::unordered_map<uint64_t, VkFormat> imageFormats;

    // These are protected by encoder.mutex_, except imageReply_ (allocMutex_).
    std::unordered_map<uint64_t, VkMemoryRequirements> imageRequirements;
    std::map<std::array<uint32_t, 11>, VkMemoryRequirements> imageCache;
    uint32_t querySerial_ = 0;
    bridge::ImageReply imageReply_{};
    vdv::Result videoReply_{};
    bool videoEnabled=false, packVideo=false, videoWindowsEnabled=false;
    std::vector<uint8_t> videoUpload;

    // Buffer size tracking: buffer handle → actual size
    std::unordered_map<uint64_t, VkDeviceSize> bufferSizes;

    // Buffer → memory binding: buffer_id → (memory_id, memory_offset)
    // ALL access (insert/erase/find) MUST hold bufferBindingsMutex_. DXVK's
    // cs / submit / frame / CreateBuffer threads call into ICD concurrently;
    // unprotected concurrent insert + find caused C0000005 in std::_Hash::find
    // when a rehash mid-find left dangling bucket pointers.
    struct BufferBinding { uint64_t memoryId; VkDeviceSize memoryOffset; };
    std::unordered_map<uint64_t, BufferBinding> bufferBindings;
    std::mutex bufferBindingsMutex_;

    // BDA forwarding: cache of host-side buffer device addresses (protected by bdaMutex_)
    std::unordered_map<uint64_t, uint64_t> bdaCache;

    // BDA optimization: flush at BindBufferMemory + Host auto-BDA
    std::unordered_set<uint64_t> bdaNeedBuffers_;

    // BDA recording: buffer IDs already emitted via RecordBDA (deduplication)
    std::unordered_set<uint64_t> bdaRecorded_;

    // Per-frame vertex/index buffer flush dedup: prevents sending same buffer data
    // multiple times per frame when the same buffer is bound on every draw call.
    // Cleared at AcquireNextImageKHR (start of next frame).
    std::unordered_set<uint64_t> flushedBuffersThisFrame_;
    std::mutex flushedBuffersMutex_;

    // GDI blit rate limiter: blit is driven by recv thread (actual rendered frames).
    // Cap at 60 FPS to avoid GDI saturation when game runs very fast.
    static constexpr int BLIT_INTERVAL_MS = 16;
    std::chrono::steady_clock::time_point lastBlitTime{};

    // Flush all small mapped memory data to encoder (call before QueueSubmit)
    void flushMappedMemory();

    // Per-batch tracking of regions already sent by flushBufferRange.
    // flushMappedMemory skips these to avoid temporal aliasing (overwriting
    // staging data with later buffer state before GPU executes the copy).
    struct FlushedRange { uint64_t memId; VkDeviceSize offset; VkDeviceSize size; };
    std::vector<FlushedRange> flushedRangesThisBatch_;

    // Flush specific buffer data based on its memory binding
    void flushBufferRange(uint64_t bufferId, VkDeviceSize offset, VkDeviceSize range);

    // Command encoder for current batch (MUST lock mutex before use — DXVK is multithreaded)
    VnEncoder encoder;
    std::mutex encoderMutex;

    // encoder.mutex_ owner tracking (deadlock diagnostic). Set by ENC_LOCK
    // RAII guard on outermost acquire, cleared on outermost release.
    // Watchdog reads on SILENT to find who blocks encoder.
    std::atomic<uint32_t>     encoderOwnerTid_{0};
    std::atomic<const char*>  encoderOwnerSite_{nullptr};

    // sendBatchLocked send timing tracker — non-zero means a send is in
    // flight on that thread; watchdog dumps if SILENT coincides with
    // long-running send.
    std::atomic<uint32_t>     sendInFlightTid_{0};
    std::atomic<uint64_t>     sendStartUs_{0};
    std::atomic<uint32_t>     sendBytesInFlight_{0};

    // --- Async recv thread ---
    // sendBatch() sends the current encoder buffer to host (non-blocking).
    // recvLoop() runs in background and receives host responses:
    //   - Updates frame pixels and blits to window
    //   - Signals acquireCV_ for vkAcquireNextImageKHR
    //   - Signals bdaCV_ for syncGetBufferDeviceAddress
    std::thread recvThread_;
    std::atomic<bool> recvRunning_{false};

    // --- Watchdog: per-ICD-entry counters dumped every 1s ---
    // Helps diagnose hangs where DXVK stops calling ICD entirely vs ICD itself
    // blocks on a mutex/condvar. If counter delta stays 0 across watchdog ticks
    // while game window is unresponsive => DXVK internal lock-up.
    enum WdCounter {
        WD_QUEUE_SUBMIT,
        WD_QUEUE_SUBMIT2,
        WD_QUEUE_PRESENT,
        WD_ACQUIRE_NEXT_IMG,
        WD_WAIT_FENCES,
        WD_GET_FENCE_STATUS,
        WD_GET_SEM_CTR,
        WD_WAIT_SEM,
        WD_SIGNAL_SEM,
        WD_MAP_MEM,
        WD_UNMAP_MEM,
        WD_FREE_MEM,
        WD_UPDATE_DESC_SETS,
        WD_BEGIN_CB,
        WD_END_CB,
        WD_RESET_FENCES,
        WD_FLUSH_BUF_RANGE,
        WD_COUNT
    };
    std::atomic<uint64_t> wdCounters_[WD_COUNT] = {};
    std::thread wdThread_;
    std::atomic<bool> wdRunning_{false};
    void startWatchdog();
    void stopWatchdog();
    void watchdogLoop();

    // Graceful host-loss handling (Track A1).
    // Set to true on recv failure / protocol error / long timeout. Effects:
    //   - transport.send() returns false immediately (no send on dead socket)
    //   - Any vkXxx entry checks this and returns VK_ERROR_DEVICE_LOST early
    //   - Long-wait condvar predicates treat it as a wake condition
    // No reconnect attempted: DXVK / D3D11 apps usually cannot recover from
    // device lost. ICD's job here is to avoid zombie / hang only. Dev/test value.
    std::atomic<bool> deviceLost_{false};

    // Ordered queue of send types — recv thread pops to know how to dispatch response.
    // true = present batch (signal acquireCV_), false = BDA query (signal bdaCV_).
    // Lock ordering: encoder.mutex_ → pendingQueueMutex_ (never reverse)
    struct PendingResponse {
        bool isPresent;
        uint32_t seqId;
        uint64_t sendTimestampUs;
        uint64_t firstSet;
    };
    std::queue<PendingResponse> pendingResponseQueue_;
    std::mutex pendingQueueMutex_;
    // Allocation callers serialize on encoder.mutex_. recvLoop never takes that lock.
    std::mutex allocMutex_;
    std::condition_variable allocCV_;
    bridge::Allocation allocReply_{};

    // Roundtrip timing: monotonic sequence ID for each batch
    uint32_t nextSeqId_ = 0;
    std::unordered_set<uint64_t> downloadCBs_;
    std::mutex downloadMutex_;
    std::condition_variable downloadCV_;
    uint32_t completedDownloadSeq_ = ~0u;
    bool downloadSubmitted_ = false;
    bool receiveDownload(const uint8_t* packet, size_t size);

    // AcquireNextImageKHR waits here for the imageIndex from the last present's response.
    std::mutex acquireMutex_;
    std::condition_variable acquireCV_;
    bool imageIndexReady_ = false;
    std::atomic<bool> firstPresented_{false};

    // syncGetBufferDeviceAddress waits here for BDA results (also guards bdaCache).
    std::mutex bdaMutex_;
    std::condition_variable bdaCV_;

    ~IcdState() { stopWatchdog(); stopRecvThread(); }
    void startRecvThread();
    void stopRecvThread();
    void recvLoop();
    bool sendBatch(bool isPresent); // send encoder buffer; isPresent=true for QueuePresent
    bool sendBatchLocked(bool isPresent, uint64_t firstSet = 0); // caller must hold encoder.mutex_

    // Trigger graceful device-lost: clear pending queues, close transport, wake
    // all blocked condvars. Idempotent — safe to call from recv thread on disconnect
    // or from any path detecting protocol error / timeout.
    void triggerDeviceLost(const char* reason);

    uint64_t syncGetBufferDeviceAddress(uint64_t bufferId);
    void blitFrameToWindow(HWND target, const std::vector<uint8_t>& pixels, uint32_t width, uint32_t height);
    // The receiver must keep reading control replies while Win7 is painting.
    std::thread paintThread;
    std::mutex paintMutex;
    HANDLE paintReady = nullptr;
    std::vector<uint8_t> pendingPixels;
    HWND pendingWindow = nullptr;
    uint32_t pendingWidth = 0, pendingHeight = 0;
    void paintLoop();

    void initDefaults();
    bool connectToHost(const char* host, uint16_t port);
};

extern IcdState g_icd;

// ICD entry point (exported from DLL)
extern "C" {
    __declspec(dllexport) PFN_vkVoidFunction VKAPI_CALL
    vk_icdGetInstanceProcAddr(VkInstance instance, const char* pName);

    // Also export as vkGetInstanceProcAddr for loader compatibility
    __declspec(dllexport) PFN_vkVoidFunction VKAPI_CALL
    vkGetInstanceProcAddr(VkInstance instance, const char* pName);
}
