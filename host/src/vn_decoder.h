#pragma once
#include "../../common/bridge_protocol.h"

// Host-side Venus command stream decoder.
// Reads binary commands and executes them on real Vulkan.

// Performance optimization switches (define to 0 to disable)
#define VBOXGPU_PERF_FENCE_SYNC      1  // Remove vkDeviceWaitIdle from QueueSubmit
#define VBOXGPU_PERF_DIRTY_TRACK     1  // ICD mapped memory dirty tracking

#include "vk_bootstrap.h"
#include "../../common/venus/vn_command.h"
#include "../../common/venus/vn_stream.h"
#include "../../common/timing.h"

#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <functional>
#include <string>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <queue>
#include <memory>

// The decoder maintains a mapping from stream handle IDs to real Vulkan objects.
// Swapchain is managed by the host (not a real Venus concept).
struct HostSwapchain {
    // Offscreen RT pool — replaces the real VkSwapchainKHR / VkSurfaceKHR
    // path. We never used the swapchain image for actual presentation
    // (frames go out via readback → LZ4 → TCP → guest GDI blit), so the
    // swapchain only existed as a render-target source. The real swapchain
    // pulled in NVIDIA driver surface-revalidation paths that proved
    // fragile under rapid resize → DEVICE_LOST. With a plain VkImage pool
    // we get the same RT semantics with none of that exposure.
    std::vector<VkImage>        images;
    std::vector<VkDeviceMemory> imageMems;   // per-image device-local backing
    std::vector<VkImageView>    imageViews;
    VkFormat                    format = VK_FORMAT_UNDEFINED;
    VkExtent2D                  extent = {};
    uint32_t                    currentImageIndex = 0;
};

class VnDecoder {
public:
    // Initialize with an already-set-up Vulkan context (instance, device, etc.)
    // The decoder uses this context to execute decoded commands.
    void init(VkPhysicalDevice physDevice, VkDevice device,
              VkQueue graphicsQueue, uint32_t graphicsFamily,
              VkSurfaceKHR surface);

    // Set host render window handle — decoder resizes it on swapchain create
    void setHwnd(HWND hwnd) { hwnd_ = hwnd; }

    // Set to true to skip GPU readback (saves ~5ms/frame, no frame return to guest)
    bool noReadback_ = false;
    // Live server only. Replay and ordinary sessions keep the same readback path.
    std::function<bool(const bridge::OverlayFrame&, VkImage, VkFormat, VkExtent2D)> overlayPresent;
    bool lowLatency_ = false; // immutable once the live session starts

    // The DXVK constructor may promote a fresh image before creating any views.
    std::unordered_map<uint64_t,VkImageCreateInfo> freshImages;
    std::unordered_map<uint64_t,std::shared_ptr<void>> externalOwners;
    bool scopedSwapImages = false;
    std::unordered_map<uint64_t, uint64_t> swapViewImages;
    bool traceShares=getenv("VBOXGPU_VIDEO_TRACE")!=nullptr;
    std::unordered_map<uint64_t,uint64_t> sharedViews;
    unsigned traceCount=0;
    void traceAccess(const char* action,uint64_t id,bool view=true);
    bool promoteImage(uint64_t id, VkImage image, const std::shared_ptr<void>& owner) {
        auto it=images_.find(id);
        if(it==images_.end() || !freshImages.count(id) || externalOwners.count(id))return false;
        externalOwners.emplace(id,owner);
        freshImages.erase(id);
        auto old=it->second;
        it->second=image;
        pendingDestroys_.push_back([this,old]{vkDestroyImage(device_,old,nullptr);});
        return true;
    }
    VkImage videoTarget(uint64_t id, uint32_t w, uint32_t h, uint32_t layers, VkFormat fmt) {
        auto v=videoImages.find(id);
        if(v==videoImages.end() || !v->second.bound || v->second.layers!=layers ||
           imageFormats_.at(id)!=fmt || imageSizes_.at(id).width!=w || imageSizes_.at(id).height!=h)
            return VK_NULL_HANDLE;
        return images_.at(id);
    }

    // Execute all commands in the stream. Returns false on error.
    bool execute(const uint8_t* data, size_t size);

    // Execute a single frame's worth of commands (up to QueuePresent).
    // Returns false if end-of-stream or error.
    bool executeOneFrame(VnStreamReader& reader);

    // Cleanup all resources created by decoded commands.
    void cleanup();

    // Get the swapchain (for main loop integration)
    HostSwapchain* getSwapchain(uint64_t id);

    // Lookup a semaphore by stream ID (for host-side acquire)
    VkSemaphore lookupSemaphore(uint64_t id) { return lookup(semaphores_, id); }

    // Get first available swapchain (for server mode)
    HostSwapchain* getFirstSwapchain() {
        if (swapchains_.empty()) return nullptr;
        return &swapchains_.begin()->second;
    }

    // Capture current swapchain image to a BMP file.
    // Returns true on success.
    bool captureScreenshot(const char* path);

    // Debug: capture any VkImage to a BMP file (for diagnosing black frames).
    void debugCaptureImage(VkImage img, VkFormat fmt, uint32_t w, uint32_t h,
                           VkImageLayout currentLayout, const char* path);

    // Frame readback: last presented frame available for TCP return
    // Double-buffered: GPU copies frame N while CPU reads frame N-1
    bool hasReadback() const { return rbReady_ >= 0; }
    const void* getReadbackData() const { return rbReady_ >= 0 ? readback_[rbReady_].mappedPtr : nullptr; }
    uint32_t getReadbackWidth() const { return rbReady_ >= 0 ? readback_[rbReady_].width : 0; }
    uint32_t getReadbackHeight() const { return rbReady_ >= 0 ? readback_[rbReady_].height : 0; }
    // bufferSize is capacity. After shrinking, compress only the current BGRA extent.
    uint32_t getReadbackSize() const { return getReadbackWidth() * getReadbackHeight() * 4u; }

    // Method-A pipeline: deferred readback wait
    // Call after sending response to overlap with guest encoding.
    void completeReadback();       // wait deferred readback fence, set rbReady_

private:
    void dispatch(uint32_t cmdType, VnStreamReader& reader, uint32_t cmdSize);

    // Command handlers
    void handleCreateRenderPass(VnStreamReader& r);
    void handleCreateShaderModule(VnStreamReader& r);
    void handleCreateDescriptorSetLayout(VnStreamReader& r, uint32_t cmdSize);
    void handleCreatePipelineLayout(VnStreamReader& r);
    void handleCreateGraphicsPipeline(VnStreamReader& r);
    void handleCreateComputePipeline(VnStreamReader& r);
    void handleCreateFramebuffer(VnStreamReader& r);
    void handleCreateCommandPool(VnStreamReader& r);
    void handleAllocateCommandBuffers(VnStreamReader& r);
    void handleBeginCommandBuffer(VnStreamReader& r);
    void handleEndCommandBuffer(VnStreamReader& r);
    void handleCmdBeginRenderPass(VnStreamReader& r);
    void handleCmdEndRenderPass(VnStreamReader& r);
    void handleCmdBeginRendering(VnStreamReader& r);
    void handleCmdBeginRenderingMRT(VnStreamReader& r);
    void handleCmdEndRendering(VnStreamReader& r);
    void handleCmdBindPipeline(VnStreamReader& r);
    void handleCmdSetViewport(VnStreamReader& r);
    void handleCmdSetScissor(VnStreamReader& r);
    void handleCmdDraw(VnStreamReader& r);
    void handleCmdDispatch(VnStreamReader& r);
    void handleCmdDispatchIndirect(VnStreamReader& r);
    void handleCmdFillBuffer(VnStreamReader& r);
    void handleCmdPushConstants(VnStreamReader& r);
    void handleCreateSemaphore(VnStreamReader& r, uint32_t cmdSize);
    void handleCreateFence(VnStreamReader& r);
    void handleQueueSubmit(VnStreamReader& r, uint32_t cmdSize);
    void handleWaitForFences(VnStreamReader& r);
    void handleResetFences(VnStreamReader& r);
    void handleCreateImage(VnStreamReader& r, uint32_t cmdSize = 0);
    void handleAllocateMemory(VnStreamReader& r);
    void handleBindImageMemory(VnStreamReader& r);
    void handleCreateImageView(VnStreamReader& r);
    void handleCreateSampler(VnStreamReader& r);
    void handleCreateDescriptorPool(VnStreamReader& r);
    void handleAllocateDescriptorSets(VnStreamReader& r);
    void handleUpdateDescriptorSets(VnStreamReader& r);
    void handleCmdBindDescriptorSets(VnStreamReader& r);
    void handleCmdPushDescriptorSet(VnStreamReader& r);
    void handleCmdSetCullMode(VnStreamReader& r);
    void handleCmdSetFrontFace(VnStreamReader& r);
    void handleCmdSetPrimitiveTopology(VnStreamReader& r);
    void handleCmdSetDepthTestEnable(VnStreamReader& r);
    void handleCmdSetDepthWriteEnable(VnStreamReader& r);
    void handleCmdSetDepthCompareOp(VnStreamReader& r);
    void handleCmdSetDepthBoundsTestEnable(VnStreamReader& r);
    void handleCmdSetDepthBiasEnable(VnStreamReader& r);
    void handleCmdSetStencilTestEnable(VnStreamReader& r);
    void handleCmdSetStencilOp(VnStreamReader& r);
    void handleCmdSetStencilCompareMask(VnStreamReader& r);
    void handleCmdSetStencilWriteMask(VnStreamReader& r);
    void handleCmdSetStencilReference(VnStreamReader& r);
    void handleCmdBindVertexBuffers(VnStreamReader& r);
    void handleCmdBindIndexBuffer(VnStreamReader& r);
    void handleCmdDrawIndexed(VnStreamReader& r);
    void handleCmdDrawIndirect(VnStreamReader& r);
    void handleCmdDrawIndexedIndirect(VnStreamReader& r);
    void handleCmdSetRasterizerDiscardEnable(VnStreamReader& r);
    void handleCmdSetPrimitiveRestartEnable(VnStreamReader& r);
    void handleCmdSetBlendConstants(VnStreamReader& r);
    void handleCmdSetDepthBias(VnStreamReader& r);
    void handleCmdCopyBuffer(VnStreamReader& r);
    void handleCmdCopyImage(VnStreamReader& r);
    void handleCmdBlitImage(VnStreamReader& r);
    void handleCmdResolveImage(VnStreamReader& r);
    void handleCmdCopyBufferToImage(VnStreamReader& r);
    void handleCopyBufToImgInline(VnStreamReader& r);
    void handleCmdUpdateBuffer(VnStreamReader& r);
    void handleCmdPipelineBarrier(VnStreamReader& r);
    void handleCreateBuffer(VnStreamReader& r);
    void handleBindBufferMemory(VnStreamReader& r);
    void handleCmdClearAttachments(VnStreamReader& r);
    void handleCmdClearImage(VnStreamReader& r, uint32_t size, bool depthStencil);
    void handleWriteMemory(VnStreamReader& r);
    // Destroy / Free handlers
    void handleDestroyBuffer(VnStreamReader& r);
    void handleDestroyImage(VnStreamReader& r);
    void handleDestroyImageView(VnStreamReader& r);
    void handleDestroyShaderModule(VnStreamReader& r);
    void handleDestroyPipeline(VnStreamReader& r);
    void handleDestroyPipelineLayout(VnStreamReader& r);
    void handleDestroyRenderPass(VnStreamReader& r);
    void handleDestroyFramebuffer(VnStreamReader& r);
    void handleDestroyCommandPool(VnStreamReader& r);
    void handleDestroySampler(VnStreamReader& r);
    void handleDestroyDescriptorPool(VnStreamReader& r);
    void handleDestroyDescriptorSetLayout(VnStreamReader& r);
    void handleDestroyFence(VnStreamReader& r);
    void handleDestroySemaphore(VnStreamReader& r);
    void handleFreeMemory(VnStreamReader& r);

    void handleBridgeCreateSwapchain(VnStreamReader& r);
    void handleBridgeDestroySwapchain(VnStreamReader& r);
    void handleBridgeAcquireNextImage(VnStreamReader& r);
    void handleBridgeQueuePresent(VnStreamReader& r, uint32_t cmdSize);
    void handleGetBufferDeviceAddress(VnStreamReader& r);
    void handleBridgeRecordBDA(VnStreamReader& r);
    void handleBridgeResetDescriptorPool(VnStreamReader& r);
    void handleBridgeFreeDescriptorSets(VnStreamReader& r);

    // Handle maps: stream ID → real Vulkan object
    template<typename T>
    void store(std::unordered_map<uint64_t, T>& map, uint64_t id, T obj) { map[id] = obj; }

    template<typename T>
    T lookup(const std::unordered_map<uint64_t, T>& map, uint64_t id) {
        auto it = map.find(id);
        if (it == map.end()) return T{};
        return it->second;
    }

    VkPhysicalDevice physDevice_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkPipelineCache pipelineCache_ = VK_NULL_HANDLE;
    std::string cachePath_;
    void loadPipelineCache();
    void releasePipelineCache();
    VkQueue graphicsQueue_ = VK_NULL_HANDLE;
    uint32_t graphicsFamily_ = 0;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    HWND hwnd_ = nullptr;  // host render window — resized on swapchain create

    std::unordered_map<uint64_t, VkRenderPass> renderPasses_;
    std::unordered_map<uint64_t, VkShaderModule> shaderModules_;
    std::unordered_map<uint64_t, VkBuffer> buffers_;
    std::unordered_map<uint64_t, VkImage> images_;
    std::unordered_map<uint64_t, VkFormat> imageFormats_; // image ID → format
    struct VideoImage { uint32_t layers; bool bound; };
    std::unordered_map<uint64_t,VideoImage> videoImages;
    std::unordered_map<uint64_t, VkExtent2D> imageSizes_; // image ID → width/height
    std::unordered_map<uint64_t, VkImageLayout> imageLayouts_; // image ID → current layout on host
    std::unordered_map<uint64_t, VkDeviceMemory> deviceMemories_;
    struct MemoryInfo { VkDeviceSize size; uint32_t type; };
    std::unordered_map<uint64_t, MemoryInfo> memoryInfo_;
    // Persistent memory maps: memId → base pointer (kept mapped across WriteMemory calls).
    // Eliminates vkMapMemory/vkUnmapMemory per-WriteMemory overhead (major perf bottleneck).
    std::unordered_map<uint64_t, void*> persistentMaps_;
    std::unordered_map<uint64_t, VkSampler> samplers_;
    std::unordered_map<uint64_t, VkDescriptorPool> descriptorPools_;
    std::unordered_map<uint64_t, VkDescriptorSet> descriptorSets_;
    std::unordered_map<uint64_t, uint64_t> descSetPool_; // setId → poolId for cleanup on pool destroy
    std::unordered_map<uint64_t, VkDescriptorSetLayout> descriptorSetLayouts_;
    std::unordered_map<uint64_t, VkPipelineLayout> pipelineLayouts_;
    std::unordered_map<uint64_t, VkPipeline> pipelines_;
    std::unordered_map<uint64_t, VkFramebuffer> framebuffers_;
    std::unordered_map<uint64_t, VkCommandPool> commandPools_;
    std::unordered_map<uint64_t, VkCommandBuffer> commandBuffers_;
    std::unordered_map<uint64_t, VkSemaphore> semaphores_;
    std::unordered_map<uint64_t, VkFence> fences_;
    std::unordered_map<uint64_t, VkImageView> imageViews_;
    std::unordered_map<uint64_t, HostSwapchain> swapchains_;
    bool dbgIs1080p_ = false;
    // Presence means a render pass is open on this CB. Value indicates swapchain use.
    std::unordered_map<uint64_t, bool> cbIsSwapchain_;
    VkSemaphore acquireSemaphore_ = VK_NULL_HANDLE; // for swapchain acquire sync
    VkFence acquireFence_ = VK_NULL_HANDLE;
    // Double-buffered readback fences: one per slot
    VkFence readbackFences_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    uint32_t lastPresentedImageIndex_ = 0; // for screenshot fidelity

    // Per-CB fence tracking: maps CB stream ID → last submit fence
    std::unordered_map<uint64_t, VkFence> cbLastFence_;
    // Fence pool: reusable fences for per-CB tracking
    std::vector<VkFence> fencePool_;
    VkFence allocateFence();
    void recycleFence(VkFence f);

    // Deferred present: collect during batch, execute after all QueueSubmits
    struct PendingPresent {
        uint64_t queueId;
        uint64_t scId;
        uint64_t waitSemId;
        bridge::OverlayFrame overlay{};
    };
    std::vector<PendingPresent> pendingPresents_;
    void flushPendingPresents();

    // Pending submit batching: consecutive QueueSubmit calls with no semaphores/fences
    // are collected and submitted together in a single vkQueueSubmit to preserve
    // Vulkan-spec ordering (multiple CBs in same VkSubmitInfo execute in order).
    struct PendingSubmitCB {
        uint64_t cbId;
        VkCommandBuffer cb;
    };
    std::vector<PendingSubmitCB> pendingSubmitCBs_;
    // Flush all pending CBs in a single vkQueueSubmit, then clear the pending list.
    // waitSem/sigSem/fence apply to the entire batch (the "last" submit's semaphores).
    void flushPendingSubmits(VkSemaphore waitSem, VkSemaphore sigSem, VkFence userFence, uint64_t waitValue = 0, uint64_t signalValue = 0);

    // Deferred destroy: collect during batch, execute after GPU is idle
    std::vector<std::function<void()>> pendingDestroys_;
    void flushPendingDestroys(bool drain=false);

    // Double-buffered frame readback infrastructure
    // Slot rbCur_ receives this frame's GPU copy (submitted async, no wait).
    // After replying, wait on this copy in low latency mode or the prior one otherwise.
    struct FrameReadback {
        VkBuffer stagingBuf = VK_NULL_HANDLE;
        VkDeviceMemory stagingMem = VK_NULL_HANDLE;
        VkCommandPool cmdPool = VK_NULL_HANDLE;
        VkCommandBuffer cmdBuf = VK_NULL_HANDLE;
        void* mappedPtr = nullptr;
        uint32_t width = 0, height = 0;
        VkDeviceSize bufferSize = 0;
        bool coherent = false;
    };
    FrameReadback readback_[2];
    bool readbackSubmitted_[2] = {false, false}; // GPU copy submitted, fence not yet waited
    int rbCur_ = 0;    // write slot for the current frame
    int rbReady_ = -1; // slot with CPU-readable data (-1 = none yet)
    int deferredReadbackSlot_ = -1; // slot awaiting readback fence (-1 = none)

    void ensureReadbackResources(int slot, uint32_t w, uint32_t h);
    bool readbackFrameAsync(uint32_t imageIndex, HostSwapchain& sc, int slot);

    bool error_ = false;

    // Buffer → memory binding tracking (for staging snapshot in CopyBuffer*)
    struct BufferMemBinding { uint64_t memoryId; VkDeviceSize memoryOffset; };
    std::unordered_map<uint64_t, BufferMemBinding> bufferBindings_;

    // Reusable staging buffer for CopyBufferToImage/CopyBuffer snapshot.
    // Prevents later WriteMemory from overwriting copy source data before
    // the GPU executes the copy (staging data lifecycle problem).
    struct CopyStagingBuf {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void* mapped = nullptr;
        VkDeviceSize capacity = 0;
    };
    // A command buffer may span many TCP packets, and multiple command buffers
    // can be recorded concurrently. Keep each upload alive until its CB resets.
    struct UploadArena {
        CopyStagingBuf current;
        std::vector<CopyStagingBuf> retired;
        VkDeviceSize used = 0;
    };
    std::unordered_map<uint64_t, UploadArena> uploads_;
    bool ensureCopyStagingBuf(UploadArena& arena, VkDeviceSize needed);
    void freeUpload(CopyStagingBuf& buf);
    std::queue<VkFence> submittedFences_;

    // Semaphore pending-signal tracking.
    // Binary semaphores start unsignaled. They enter "pending-signal" state when:
    //   (a) submitted as signalSemaphore in vkQueueSubmit, or
    //   (b) passed to vkAcquireNextImageKHR (presentation engine will signal it).
    // A QueueSubmit that waits on a semaphore NOT in this set would GPU-deadlock
    // (semaphore never signaled). In that case we skip the wait.
    // Entry is removed (consumed) when the semaphore is used as a wait.
    std::unordered_set<uint64_t> semPendingSignal_; // stream semaphore IDs

public:
    std::unordered_map<uint64_t, uint64_t> downloadBufferSizes;
    std::unordered_map<uint64_t, std::vector<BridgeDownload>> cbDownloads;
    std::vector<BridgeDownload> submittedDownloads;
    std::vector<std::vector<uint8_t>> downloadPackets;
    void downloadCommand(VnStreamReader& r, uint32_t cmdSize);
    bool finishDownloads();

    // BDA query results: accumulated during execute(), consumed by server
    struct BdaResult { uint64_t bufferId; uint64_t address; };
    std::vector<BdaResult> pendingBdaResults_;
    bridge::ImageReply queryImage(const bridge::ImageQuery& q);
    bridge::Allocation allocation_{};
    uint64_t allocationCalls_ = 0;

    // Buffer usage tracking for auto-BDA on BindBufferMemory
    std::unordered_map<uint64_t, uint32_t> bufferUsageFlags_;

    // BDA replay patching: map live GPU addresses → replay GPU addresses
    // Populated when RecordBDA command is processed after BindBufferMemory (AutoBDA).
    std::unordered_map<uint64_t, uint64_t> replayBdaByBufferId_; // bufId → replay GPU addr
    std::unordered_map<uint64_t, uint64_t> liveBdaToReplayBda_;  // live addr → replay addr
    // Memory IDs that have BDA buffers bound — only these need BDA patching in WriteMemory.
    // Populated in handleBindBufferMemory when buffer has SHADER_DEVICE_ADDRESS_BIT.
    std::unordered_set<uint64_t> bdaMemoryIds_;
    bool bdaAllIdentical_ = true;  // true when all live==replay (local run), skip scanning

    // Roundtrip timing: seqId from the most recent TimingSeq command in this batch
    uint32_t currentSeqId_ = 0;
    uint64_t batchRecvUs_ = 0;  // set by server before execute()

    // (R5) First fatal VK error seen this session. Sticky — set once, never
    // cleared. Sent back to ICD via response trailer so guest can trigger
    // device-removal path without waiting for socket close. 0 = OK, nonzero =
    // negative VkResult value cast to int32 then to uint32 wire (e.g. -4
    // VK_ERROR_DEVICE_LOST → 0xFFFFFFFC).
    std::atomic<int32_t> firstVkError_{0};
    void recordVkError(VkResult r, const char* where) {
        if (r >= 0 || r == VK_NOT_READY || r == VK_TIMEOUT ||
            r == VK_SUBOPTIMAL_KHR) return; // not a fatal error
        int32_t expected = 0;
        if (firstVkError_.compare_exchange_strong(expected, (int32_t)r,
                std::memory_order_acq_rel)) {
            fprintf(stderr, "[Decoder] FIRST FATAL VK ERROR: %d at %s\n",
                    (int)r, where ? where : "?");
        }
    }
    int32_t getFirstVkError() const {
        return firstVkError_.load(std::memory_order_acquire);
    }

    // Cross-batch fence: wait for previous batch's GPU work before WriteMemory.
    // Prevents GPU still reading transform data when CPU overwrites it for next batch.
    VkFence lastBatchFence_ = VK_NULL_HANDLE;  // last fence submitted in previous batch
    bool    lastBatchWaitPending_ = false;      // true until first WriteMemory this batch waits it

    // Frame-level timing: tracks each present through the pipeline
    uint32_t frameCounter_ = 0; // monotonic, incremented per present
    struct FrameTiming {
        uint32_t frameId = 0;
        uint64_t presentUs = 0;   // when vkQueuePresentKHR was called
        uint64_t readbackUs = 0;  // when readback fence was waited (data CPU-accessible)
    };
    // Per-slot timing (matches readback_[2] double buffer)
    FrameTiming slotTiming_[2];
    // The timing for the frame whose pixels are currently in rbReady_
    FrameTiming readyFrameTiming_;

    // --- Async BDA patching thread pool ---
    static constexpr int kWriteMemoryThreads = 3;
    static constexpr uint32_t kAsyncBdaPatchThreshold = 4096;
    struct BdaPatchWork {
        uint8_t* dst; uint32_t size;
        const std::unordered_map<uint64_t, uint64_t>* bdaMap;
    };
    std::vector<std::thread> wmThreads_;
    std::queue<BdaPatchWork> wmQueue_;
    std::mutex wmMutex_;
    std::condition_variable wmCV_;
    std::atomic<int> wmPending_{0};
    std::mutex wmDoneMutex_;
    std::condition_variable wmDoneCV_;
    bool wmShutdown_ = false;
    void wmWorkerLoop();
    void enqueueBdaPatch(uint8_t* dst, uint32_t size);
    void waitPendingWrites();
    void initWriteMemoryPool();
    void shutdownWriteMemoryPool();
};
