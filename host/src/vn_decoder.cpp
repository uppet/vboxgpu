#include "../../common/bridge_video.h"
#include "vn_decoder.h"
#include "../../common/venus/vn_gen_decode.h"
#include "win_capture.h"
#include <fstream>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// --- Async BDA patching thread pool ---
void VnDecoder::initWriteMemoryPool() {
    wmShutdown_ = false;
    for (int i = 0; i < kWriteMemoryThreads; i++)
        wmThreads_.emplace_back(&VnDecoder::wmWorkerLoop, this);
}
void VnDecoder::shutdownWriteMemoryPool() {
    { std::lock_guard<std::mutex> lk(wmMutex_); wmShutdown_ = true; }
    wmCV_.notify_all();
    for (auto& t : wmThreads_) if (t.joinable()) t.join();
    wmThreads_.clear();
}
void VnDecoder::wmWorkerLoop() {
    while (true) {
        BdaPatchWork w;
        { std::unique_lock<std::mutex> lk(wmMutex_);
          wmCV_.wait(lk, [this]{ return !wmQueue_.empty() || wmShutdown_; });
          if (wmShutdown_ && wmQueue_.empty()) return;
          w = wmQueue_.front(); wmQueue_.pop(); }
        for (uint32_t k = 0; k + 8 <= w.size; k += 8) {
            uint64_t v; memcpy(&v, w.dst + k, 8);
            auto it = w.bdaMap->find(v);
            if (it != w.bdaMap->end()) memcpy(w.dst + k, &it->second, 8);
        }
        if (wmPending_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            std::lock_guard<std::mutex> lk(wmDoneMutex_);
            wmDoneCV_.notify_all();
        }
    }
}
void VnDecoder::enqueueBdaPatch(uint8_t* dst, uint32_t size) {
    wmPending_.fetch_add(1, std::memory_order_acq_rel);
    { std::lock_guard<std::mutex> lk(wmMutex_);
      wmQueue_.push({dst, size, &liveBdaToReplayBda_}); }
    wmCV_.notify_one();
}
void VnDecoder::waitPendingWrites() {
    if (wmPending_.load(std::memory_order_acquire) == 0) return;
    std::unique_lock<std::mutex> lk(wmDoneMutex_);
    wmDoneCV_.wait(lk, [this]{ return wmPending_.load(std::memory_order_acquire) == 0; });
}

// Only the Host may choose the cache location. Never read a pipeline cache from
// the writable Guest Additions share. Replacement is atomic across sessions.
static constexpr size_t maxCacheSize = 128u << 20;
void VnDecoder::loadPipelineCache() {
    const char* file = getenv("VBOXGPU_PIPELINE_CACHE");
    if (!file || !*file) return;
    cachePath_ = file;
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physDevice_, &props);
    VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    std::vector<uint8_t> data;
    std::ifstream in(cachePath_, std::ios::binary | std::ios::ate);
    if (in) {
        auto len = static_cast<size_t>(in.tellg());
        VkPipelineCacheHeaderVersionOne hdr{};
        if (len >= sizeof(hdr) && len <= maxCacheSize) {
            in.seekg(0);
            data.resize(len);
            if (in.read(reinterpret_cast<char*>(data.data()), len)) {
                memcpy(&hdr, data.data(), sizeof(hdr));
                if (hdr.headerSize == sizeof(hdr) && hdr.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
                    hdr.vendorID == props.vendorID && hdr.deviceID == props.deviceID &&
                    !memcmp(hdr.pipelineCacheUUID, props.pipelineCacheUUID, VK_UUID_SIZE)) {
                    info.initialDataSize = len;
                    info.pInitialData = data.data();
                }
            }
        }
    }
    if (vkCreatePipelineCache(device_, &info, nullptr, &pipelineCache_) != VK_SUCCESS) {
        info.initialDataSize = 0;
        info.pInitialData = nullptr;
        if (vkCreatePipelineCache(device_, &info, nullptr, &pipelineCache_) != VK_SUCCESS)
            pipelineCache_ = VK_NULL_HANDLE;
    }
    fprintf(stderr, "[PipelineCache] enabled=%d initial=%zu\n", int(pipelineCache_ != VK_NULL_HANDLE), info.initialDataSize);
}
void VnDecoder::releasePipelineCache() {
    if (!pipelineCache_) return;
    size_t len = 0;
    if (vkGetPipelineCacheData(device_, pipelineCache_, &len, nullptr) == VK_SUCCESS &&
        len && len <= maxCacheSize) {
        std::vector<uint8_t> data(len);
        if (vkGetPipelineCacheData(device_, pipelineCache_, &len, data.data()) == VK_SUCCESS) {
            auto path = cachePath_ + "." + std::to_string(GetCurrentProcessId()) + "." +
                        std::to_string(GetCurrentThreadId()) + ".tmp";
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(data.data()), len);
            out.close();
            if (out && MoveFileExA(path.c_str(), cachePath_.c_str(), MOVEFILE_REPLACE_EXISTING))
                fprintf(stderr, "[PipelineCache] saved=%zu\n", len);
            else DeleteFileA(path.c_str());
        }
    }
    vkDestroyPipelineCache(device_, pipelineCache_, nullptr);
    pipelineCache_ = VK_NULL_HANDLE;
}

void VnDecoder::init(VkPhysicalDevice physDevice, VkDevice device,
                     VkQueue graphicsQueue, uint32_t graphicsFamily,
                     VkSurfaceKHR surface) {
    physDevice_ = physDevice;
    device_ = device;
    graphicsQueue_ = graphicsQueue;
    graphicsFamily_ = graphicsFamily;
    surface_ = surface;
    loadPipelineCache();

    // Create semaphore + fence for swapchain acquire synchronization
    VkSemaphoreCreateInfo si{}; si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    vkCreateSemaphore(device_, &si, nullptr, &acquireSemaphore_);
    VkFenceCreateInfo fi{}; fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    vkCreateFence(device_, &fi, nullptr, &acquireFence_);
    // Double-buffered readback fences: start SIGNALED so first reset is valid
    VkFenceCreateInfo fi3{}; fi3.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fi3.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(device_, &fi3, nullptr, &readbackFences_[0]);
    vkCreateFence(device_, &fi3, nullptr, &readbackFences_[1]);
    initWriteMemoryPool();
}

VkFence VnDecoder::allocateFence() {
    while (!fencePool_.empty()) {
        VkFence f = fencePool_.back();
        fencePool_.pop_back();
        if (f == VK_NULL_HANDLE) continue;  // skip corrupted null handles
        vkResetFences(device_, 1, &f);
        return f;
    }
    VkFence f = VK_NULL_HANDLE;
    VkFenceCreateInfo fi{}; fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    vkCreateFence(device_, &fi, nullptr, &f);
    return f;
}

void VnDecoder::recycleFence(VkFence f) {
    if (fencePool_.size() < 64) {
        fencePool_.push_back(f);
    } else {
        vkDestroyFence(device_, f, nullptr);  // cap pool at 64
    }
}

bool VnDecoder::execute(const uint8_t* data, size_t size) {
    pendingPresents_.clear();
    pendingBdaResults_.clear();
    submittedDownloads.clear();
    downloadPackets.clear();
    allocation_ = {};
    VnStreamReader reader(data, size);
    // Per-batch profiling: count commands and time by type
    static const bool profile = getenv("VBOXGPU_PROFILE") != nullptr;
    static std::atomic<uint64_t> batchNum{0};
    uint64_t thisBatch = ++batchNum;
    uint64_t cmdCount = 0;
    auto batchStart = rtNowUs();
    // Track slowest command + per-type cumulative time
    uint32_t slowestCmd = 0; double slowestMs = 0;
    std::unordered_map<uint32_t, double> cmdTotalMs;
    std::unordered_map<uint32_t, uint64_t> cmdTypeCnt;
    while (reader.hasMore() && !error_) {
        // Record position before reading header
        const uint8_t* cmdStart = reader.currentPtr();

        uint32_t cmdType = reader.readU32();
        uint32_t cmdSize = reader.readU32();

        if (cmdType == VN_CMD_BRIDGE_EndOfStream)
            break;

        // Guard against corrupt stream: cmdSize must cover at least the 8-byte header
        if (cmdSize < 8) {
            fprintf(stderr, "[Decoder] ERROR: cmdSize=%u < 8 for cmd=%u, aborting batch\n",
                    cmdSize, cmdType);
            error_ = true;
            break;
        }

        auto start = profile ? rtNowUs() : 0;
        dispatch(cmdType, reader, cmdSize);
        if (profile) {
            double ms = (rtNowUs() - start) / 1000.0;
            if (ms > slowestMs) { slowestMs = ms; slowestCmd = cmdType; }
            cmdTotalMs[cmdType] += ms;
            cmdTypeCnt[cmdType]++;
            cmdCount++;
        }

        // Ensure reader is at the correct position for the next command.
        size_t cmdStartOff = cmdStart - data;
        size_t nextOff = cmdStartOff + cmdSize;
        size_t currentOff = reader.currentPtr() - data;
        if (currentOff != nextOff && nextOff <= size) {
            reader.setPos(nextOff);
        }
    }
    if (profile && size > 1024*1024) {
        double batchMs = (rtNowUs() - batchStart) / 1000.0;
        fprintf(stderr, "[Batch#%llu] %llu cmds / %zuMB in %.2fms → slowest: cmd=0x%x %.2fms\n",
                (unsigned long long)thisBatch, (unsigned long long)cmdCount, size/(1024*1024),
                batchMs, slowestCmd, slowestMs);
        // Top-5 by cumulative time
        std::vector<std::pair<uint32_t,double>> sorted(cmdTotalMs.begin(), cmdTotalMs.end());
        std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b){ return a.second > b.second; });
        int topN = (int)std::min((size_t)5, sorted.size());
        for (int i = 0; i < topN; i++) {
            uint32_t ct = sorted[i].first;
            fprintf(stderr, "  [type=0x%x] total=%.2fms  count=%llu  avg=%.3fms\n",
                    ct, sorted[i].second,
                    (unsigned long long)cmdTypeCnt[ct],
                    sorted[i].second / (double)cmdTypeCnt[ct]);
        }
    }
    if (error_) {
        waitPendingWrites();
        return false;
    }
    // All QueueSubmits in this batch have been decoded.
    // Flush any remaining collected CBs (those with no signal semaphore / fence
    // that were collected for batch ordering but never triggered by sync).
    flushPendingSubmits(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    if (!submittedDownloads.empty() && !finishDownloads()) return false;
    // Now flush deferred Presents so the GPU work is done before presenting.
    RT_LOG(currentSeqId_, "T4", "decode done, flushing presents");
    flushPendingPresents();
    // Wait for async BDA patching before destroys can free memory
    waitPendingWrites();
    flushPendingDestroys();
    // Ensure destroys are flushed even on error path (defence in depth)
    if (!pendingDestroys_.empty()) flushPendingDestroys();
    RT_LOG(currentSeqId_, "T5", "execute done, total=%.2fms",
           (rtNowUs() - batchRecvUs_) / 1000.0);
    // Periodic diagnostic: dump all map sizes to detect accumulation over time
    if (thisBatch % 300 == 0) {
        fprintf(stderr,
            "[DIAG batch=%llu] images=%zu imgFmts=%zu imgSizes=%zu imgLayouts=%zu"
            " bufs=%zu bufUsage=%zu bufBinds=%zu"
            " cmdBufs=%zu cbLastFence=%zu cmdPools=%zu"
            " descSets=%zu descSetPool=%zu descPools=%zu"
            " memories=%zu persistentMaps=%zu"
            " rp=%zu shader=%zu pl=%zu plLayout=%zu fb=%zu"
            " sem=%zu fences=%zu semSignal=%zu fencePool=%zu"
            " swapchains=%zu imgViews=%zu samplers=%zu"
            " bdaReplay=%zu bdaLive=%zu bdaMemIds=%zu bdaIdent=%d"
            " uploadCBs=%zu"
            "\n",
            (unsigned long long)thisBatch,
            images_.size(), imageFormats_.size(), imageSizes_.size(), imageLayouts_.size(),
            buffers_.size(), bufferUsageFlags_.size(), bufferBindings_.size(),
            commandBuffers_.size(), cbLastFence_.size(), commandPools_.size(),
            descriptorSets_.size(), descSetPool_.size(), descriptorPools_.size(),
            deviceMemories_.size(), persistentMaps_.size(),
            renderPasses_.size(), shaderModules_.size(), pipelines_.size(),
            pipelineLayouts_.size(), framebuffers_.size(),
            semaphores_.size(), fences_.size(), semPendingSignal_.size(), fencePool_.size(),
            swapchains_.size(), imageViews_.size(), samplers_.size(),
            replayBdaByBufferId_.size(), liveBdaToReplayBda_.size(),
            bdaMemoryIds_.size(), (int)bdaAllIdentical_,
            uploads_.size());
        fflush(stderr);
    }
    return !error_;
}

bool VnDecoder::executeOneFrame(VnStreamReader& reader) {
    while (reader.hasMore() && !error_) {
        size_t cmdStartPos = reader.pos();

        uint32_t cmdType = reader.readU32();
        uint32_t cmdSize = reader.readU32();

        if (cmdType == VN_CMD_BRIDGE_EndOfStream)
            return false;

        dispatch(cmdType, reader, cmdSize);

        // Ensure reader advances exactly cmdSize bytes (same protection as execute())
        size_t nextPos = cmdStartPos + cmdSize;
        if (reader.pos() != nextPos)
            reader.setPos(nextPos);

        if (cmdType == VN_CMD_BRIDGE_QueuePresent)
            return true; // frame boundary
    }
    return false;
}

void VnDecoder::dispatch(uint32_t cmdType, VnStreamReader& reader, uint32_t cmdSize) {
#ifdef VBOXGPU_VERBOSE
    fprintf(stderr, "[Decoder] cmd=%u size=%u\n", cmdType, cmdSize);
#endif
    switch (cmdType) {
    case VN_CMD_vkCreateRenderPass:       handleCreateRenderPass(reader); break;
    case VN_CMD_vkCreateShaderModule:     handleCreateShaderModule(reader); break;
    case VN_CMD_vkCreateDescriptorSetLayout: handleCreateDescriptorSetLayout(reader, cmdSize); break;
    case VN_CMD_vkCreatePipelineLayout:   handleCreatePipelineLayout(reader); break;
    case VN_CMD_vkCreateGraphicsPipelines: {
        // Bound optional fields to this command, not the rest of the TCP batch.
        if (cmdSize < 68 || cmdSize - 8 > reader.remaining()) { error_ = true; break; }
        VnStreamReader pipeline(reader.currentPtr(), cmdSize - 8);
        handleCreateGraphicsPipeline(pipeline);
        reader.skip(cmdSize - 8);
        break;
    }
    case VN_CMD_vkCreateComputePipelines:handleCreateComputePipeline(reader); break;
    case VN_CMD_vkCreateFramebuffer:      handleCreateFramebuffer(reader); break;
    case VN_CMD_vkCreateCommandPool:      handleCreateCommandPool(reader); break;
    case VN_CMD_vkAllocateCommandBuffers: handleAllocateCommandBuffers(reader); break;
    case VN_CMD_vkBeginCommandBuffer:     handleBeginCommandBuffer(reader); break;
    case VN_CMD_vkEndCommandBuffer:       handleEndCommandBuffer(reader); break;
    case VN_CMD_vkCmdBeginRenderPass:     handleCmdBeginRenderPass(reader); break;
    case VN_CMD_vkCmdBeginRendering:      handleCmdBeginRendering(reader); break;
    case VN_CMD_BRIDGE_BeginRenderingMRT: handleCmdBeginRenderingMRT(reader); break;
    case VN_CMD_vkCmdEndRendering:        handleCmdEndRendering(reader); break;
    case VN_CMD_vkCmdEndRenderPass:       handleCmdEndRenderPass(reader); break;
    case VN_CMD_vkCmdBindPipeline:        handleCmdBindPipeline(reader); break;
    case VN_CMD_vkCmdSetViewport:         handleCmdSetViewport(reader); break;
    case VN_CMD_vkCmdSetScissor:          handleCmdSetScissor(reader); break;
    case VN_CMD_vkCmdSetCullMode:         handleCmdSetCullMode(reader); break;
    case VN_CMD_vkCmdSetFrontFace:        handleCmdSetFrontFace(reader); break;
    case VN_CMD_vkCmdSetPrimitiveTopology:handleCmdSetPrimitiveTopology(reader); break;
    case VN_CMD_vkCmdSetDepthTestEnable:  handleCmdSetDepthTestEnable(reader); break;
    case VN_CMD_vkCmdSetDepthWriteEnable: handleCmdSetDepthWriteEnable(reader); break;
    case VN_CMD_vkCmdSetDepthCompareOp:   handleCmdSetDepthCompareOp(reader); break;
    case VN_CMD_vkCmdSetDepthBoundsTestEnable: handleCmdSetDepthBoundsTestEnable(reader); break;
    case VN_CMD_vkCmdSetDepthBiasEnable:  handleCmdSetDepthBiasEnable(reader); break;
    case VN_CMD_vkCmdSetStencilTestEnable: handleCmdSetStencilTestEnable(reader); break;
    case VN_CMD_vkCmdSetStencilOp:        handleCmdSetStencilOp(reader); break;
    case VN_CMD_vkCmdSetStencilCompareMask: handleCmdSetStencilCompareMask(reader); break;
    case VN_CMD_vkCmdSetStencilWriteMask: handleCmdSetStencilWriteMask(reader); break;
    case VN_CMD_vkCmdSetStencilReference: handleCmdSetStencilReference(reader); break;
    case VN_CMD_vkCmdBindVertexBuffers:   handleCmdBindVertexBuffers(reader); break;
    case VN_CMD_vkCmdBindIndexBuffer:     handleCmdBindIndexBuffer(reader); break;
    case VN_CMD_vkCmdDrawIndexed:         handleCmdDrawIndexed(reader); break;
    case VN_CMD_vkCmdDrawIndirect:        handleCmdDrawIndirect(reader); break;
    case VN_CMD_vkCmdDrawIndexedIndirect: handleCmdDrawIndexedIndirect(reader); break;
    case VN_CMD_vkCmdSetRasterizerDiscardEnable: handleCmdSetRasterizerDiscardEnable(reader); break;
    case VN_CMD_vkCmdSetPrimitiveRestartEnable: handleCmdSetPrimitiveRestartEnable(reader); break;
    case VN_CMD_vkCmdSetBlendConstants:   handleCmdSetBlendConstants(reader); break;
    case VN_CMD_vkCmdSetDepthBias:        handleCmdSetDepthBias(reader); break;
    case VN_CMD_vkCmdCopyBuffer:          handleCmdCopyBuffer(reader); break;
    case VN_CMD_vkCmdCopyImage:           handleCmdCopyImage(reader); break;
    case VN_CMD_vkCmdBlitImage:           handleCmdBlitImage(reader); break;
    case VN_CMD_vkCmdResolveImage:        handleCmdResolveImage(reader); break;
    case VN_CMD_BRIDGE_CopyImageToBuffer: downloadCommand(reader, cmdSize); break;
    case VN_CMD_vkCmdCopyBufferToImage:   handleCmdCopyBufferToImage(reader); break;
    case VN_CMD_BRIDGE_CopyBufToImgInline: handleCopyBufToImgInline(reader); break;
    case VN_CMD_vkCmdUpdateBuffer:        handleCmdUpdateBuffer(reader); break;
    case VN_CMD_vkCmdDraw:                handleCmdDraw(reader); break;
    case VN_CMD_vkCmdDispatch:           handleCmdDispatch(reader); break;
    case VN_CMD_vkCmdDispatchIndirect:   handleCmdDispatchIndirect(reader); break;
    case VN_CMD_vkCmdFillBuffer:         handleCmdFillBuffer(reader); break;
    case VN_CMD_vkCmdPushConstants:      handleCmdPushConstants(reader); break;
    case VN_CMD_vkCreateImage:           handleCreateImage(reader, cmdSize); break;
    case VN_CMD_vkAllocateMemory:        handleAllocateMemory(reader); break;
    case VN_CMD_vkBindImageMemory:       handleBindImageMemory(reader); break;
    case VN_CMD_vkCreateImageView:       handleCreateImageView(reader); break;
    case VN_CMD_vkCreateSampler:         handleCreateSampler(reader); break;
    case VN_CMD_vkCreateDescriptorPool:  handleCreateDescriptorPool(reader); break;
    case VN_CMD_vkAllocateDescriptorSets:handleAllocateDescriptorSets(reader); break;
    case VN_CMD_vkUpdateDescriptorSets:  handleUpdateDescriptorSets(reader); break;
    case VN_CMD_vkCmdBindDescriptorSets: handleCmdBindDescriptorSets(reader); break;
    case VN_CMD_vkCmdPushDescriptorSet:  handleCmdPushDescriptorSet(reader); break;
    case VN_CMD_vkCmdPipelineBarrier2: {
        if (cmdSize < 28 || cmdSize - 8 > reader.remaining()) { error_ = true; break; }
        VnStreamReader barrier(reader.currentPtr(), cmdSize - 8);
        handleCmdPipelineBarrier(barrier);
        reader.skip(cmdSize - 8);
        break;
    }
    case VN_CMD_vkCreateSemaphore:        handleCreateSemaphore(reader, cmdSize); break;
    case VN_CMD_vkCreateFence:            handleCreateFence(reader); break;
    case VN_CMD_vkQueueSubmit:            handleQueueSubmit(reader, cmdSize); break;
    case VN_CMD_vkWaitForFences:          handleWaitForFences(reader); break;
    case VN_CMD_vkResetFences:            handleResetFences(reader); break;
    case VN_CMD_vkCreateBuffer:           handleCreateBuffer(reader); break;
    case VN_CMD_vkBindBufferMemory:       handleBindBufferMemory(reader); break;
    case VN_CMD_vkCmdClearAttachments:    handleCmdClearAttachments(reader); break;
    case VN_CMD_vkCmdClearColorImage:
    case VN_CMD_vkCmdClearDepthStencilImage:
        handleCmdClearImage(reader, cmdSize, cmdType == VN_CMD_vkCmdClearDepthStencilImage);
        break;
    // Destroy / Free
    case VN_CMD_vkDestroyBuffer:          handleDestroyBuffer(reader); break;
    case VN_CMD_vkDestroyImage:           handleDestroyImage(reader); break;
    case VN_CMD_vkDestroyImageView:       handleDestroyImageView(reader); break;
    case VN_CMD_vkDestroyShaderModule:    handleDestroyShaderModule(reader); break;
    case VN_CMD_vkDestroyPipeline:        handleDestroyPipeline(reader); break;
    case VN_CMD_vkDestroyPipelineLayout:  handleDestroyPipelineLayout(reader); break;
    case VN_CMD_vkDestroyRenderPass:      handleDestroyRenderPass(reader); break;
    case VN_CMD_vkDestroyFramebuffer:     handleDestroyFramebuffer(reader); break;
    case VN_CMD_vkDestroyCommandPool:     handleDestroyCommandPool(reader); break;
    case VN_CMD_vkDestroySampler:         handleDestroySampler(reader); break;
    case VN_CMD_vkDestroyDescriptorPool:  handleDestroyDescriptorPool(reader); break;
    case VN_CMD_vkDestroyDescriptorSetLayout: handleDestroyDescriptorSetLayout(reader); break;
    case VN_CMD_vkDestroyFence:           handleDestroyFence(reader); break;
    case VN_CMD_vkDestroySemaphore:       handleDestroySemaphore(reader); break;
    case VN_CMD_vkFreeMemory:             handleFreeMemory(reader); break;
    case VN_CMD_BRIDGE_WriteMemory:       handleWriteMemory(reader); break;
    case VN_CMD_BRIDGE_CreateSwapchain:   handleBridgeCreateSwapchain(reader); break;
    case VN_CMD_BRIDGE_DestroySwapchain:  handleBridgeDestroySwapchain(reader); break;
    case VN_CMD_BRIDGE_AcquireNextImage:  handleBridgeAcquireNextImage(reader); break;
    case VN_CMD_BRIDGE_QueuePresent:      handleBridgeQueuePresent(reader, cmdSize); break;
    case VN_CMD_BRIDGE_GetBufferDeviceAddress: handleGetBufferDeviceAddress(reader); break;
    case VN_CMD_BRIDGE_RecordBDA:           handleBridgeRecordBDA(reader); break;
    case VN_CMD_BRIDGE_ResetDescriptorPool: handleBridgeResetDescriptorPool(reader); break;
    case VN_CMD_BRIDGE_FreeDescriptorSets:  handleBridgeFreeDescriptorSets(reader); break;
    case VN_CMD_BRIDGE_TimingSeq: {
        currentSeqId_ = reader.readU32();
        uint64_t guestTs = reader.readU64(); (void)guestTs;
        RT_LOG(currentSeqId_, "T3", "timing marker received");
        break;
    }
    default:
        fprintf(stderr, "[Decoder] Unknown command type %u, skipping\n", cmdType);
        // Don't set error — just skip (cmdSize-based framing will advance past it)
        break;
    }
}

// --- Resource creation handlers ---

void VnDecoder::handleCreateRenderPass(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t rpId = r.readU64();
    uint32_t attachCount = r.readU32();

    std::vector<VkAttachmentDescription> attachments(attachCount);
    for (uint32_t i = 0; i < attachCount; i++) {
        attachments[i] = {};
        attachments[i].format = static_cast<VkFormat>(r.readU32());
        attachments[i].samples = VK_SAMPLE_COUNT_1_BIT;
        attachments[i].loadOp = static_cast<VkAttachmentLoadOp>(r.readU32());
        attachments[i].storeOp = static_cast<VkAttachmentStoreOp>(r.readU32());
        attachments[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachments[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachments[i].initialLayout = static_cast<VkImageLayout>(r.readU32());
        attachments[i].finalLayout = static_cast<VkImageLayout>(r.readU32());
    }

    VkAttachmentReference colorRef{};
    colorRef.attachment = 0;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    info.attachmentCount = attachCount;
    info.pAttachments = attachments.data();
    info.subpassCount = 1;
    info.pSubpasses = &subpass;
    info.dependencyCount = 1;
    info.pDependencies = &dep;

    VkRenderPass rp;
    if (vkCreateRenderPass(device_, &info, nullptr, &rp) != VK_SUCCESS) {
        error_ = true;
        return;
    }
    store(renderPasses_, rpId, rp);
}

void VnDecoder::handleCreateShaderModule(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t moduleId = r.readU64();
    uint32_t codeSize = r.readU32();

    std::vector<uint32_t> code((codeSize + 3) / 4);
    r.readBytes(code.data(), codeSize);

    VkShaderModuleCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.codeSize = codeSize;
    info.pCode = code.data();

    // Verify SPIR-V integrity + dump shader for pipeline 351's modules (id=352,353)
    static int smLog = 0;
    if (smLog++ < 20) {
        uint32_t magic = codeSize >= 4 ? code[0] : 0;
        fprintf(stderr, "[ShaderMod] id=%llu size=%u magic=0x%08x %s\n",
                (unsigned long long)moduleId, codeSize, magic,
                magic == 0x07230203 ? "OK" : "BAD_MAGIC!");
    }
    // Dump SPIR-V for pipeline 351's shader modules (352=vert, 353=frag)
    if (moduleId == 352 || moduleId == 353) {
        char path[256];
        snprintf(path, sizeof(path), "S:\\bld\\vboxgpu\\dumps\\shader_%llu.spv",
                 (unsigned long long)moduleId);
        FILE* f = fopen(path, "wb");
        if (f) { fwrite(code.data(), 1, codeSize, f); fclose(f); }
        fprintf(stderr, "[ShaderMod] Dumped id=%llu to %s (%u bytes)\n",
                (unsigned long long)moduleId, path, codeSize);
    }
    VkShaderModule mod;
    if (vkCreateShaderModule(device_, &info, nullptr, &mod) != VK_SUCCESS) {
        error_ = true;
        return;
    }
    store(shaderModules_, moduleId, mod);
}

void VnDecoder::handleCreateDescriptorSetLayout(VnStreamReader& r, uint32_t cmdSize) {
    const size_t begin = r.pos();
    size_t payloadStart = r.pos();
    uint64_t deviceId = r.readU64();
    uint64_t layoutId = r.readU64();
    uint32_t bindingCount = r.readU32();

    // Calculate expected payload size for old format (no immutable samplers)
    // payload: 8(deviceId) + 8(layoutId) + 4(bindingCount) + bindingCount * 16
    size_t oldPayloadSize = 8 + 8 + 4 + bindingCount * 16;
    size_t cmdPayload = cmdSize - 8; // subtract cmd header (cmdType + cmdSize)
    bool hasImmutSamplers = (cmdPayload > oldPayloadSize);

    std::vector<VkDescriptorSetLayoutBinding> bindings(bindingCount);
    std::vector<std::vector<VkSampler>> immutableSamplers(bindingCount);
    for (uint32_t i = 0; i < bindingCount; i++) {
        bindings[i] = {};
        bindings[i].binding = r.readU32();
        bindings[i].descriptorType = static_cast<VkDescriptorType>(r.readU32());
        bindings[i].descriptorCount = r.readU32();
        bindings[i].stageFlags = r.readU32();
        // Decode immutable sampler IDs (only if new-format stream)
        if (hasImmutSamplers) {
            uint32_t immCount = r.readU32();
            if (immCount > 0 && immCount <= bindings[i].descriptorCount) {
                immutableSamplers[i].resize(immCount);
                for (uint32_t s = 0; s < immCount; s++) {
                    uint64_t samId = r.readU64();
                    immutableSamplers[i][s] = lookup(samplers_, samId);
                }
                bindings[i].pImmutableSamplers = immutableSamplers[i].data();
            }
        }
    }

    VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    info.bindingCount = bindingCount;
    info.pBindings = bindings.data();
    VkDescriptorSetLayoutBindingFlagsCreateInfo ext{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    std::vector<VkDescriptorBindingFlags> flags;
    if (cmdPayload > r.pos() - begin) {
        if (cmdPayload - (r.pos() - begin) != 4ull + 4ull * bindingCount) { error_ = true; return; }
        info.flags = r.readU32();
        flags.resize(bindingCount);
        for (auto& f : flags) f = r.readU32();
        ext.bindingCount = bindingCount;
        ext.pBindingFlags = flags.data();
        info.pNext = &ext;
    }

    VkDescriptorSetLayout layout;
    VkResult vr = vkCreateDescriptorSetLayout(device_, &info, nullptr, &layout);
    if (vr != VK_SUCCESS) { error_ = true; return; }
    // Log bindings with immutable sampler info
    static int dslLog = 0;
    if (dslLog < 10) {
        fprintf(stderr, "[Decoder] CreateDSL: id=%llu bindings=%u", (unsigned long long)layoutId, bindingCount);
        for (uint32_t i = 0; i < bindingCount; i++) {
            fprintf(stderr, " [b=%u type=%u cnt=%u imm=%zu]",
                bindings[i].binding, bindings[i].descriptorType,
                bindings[i].descriptorCount, immutableSamplers[i].size());
        }
        fprintf(stderr, " result=%d\n", (int)vr);
        dslLog++;
    }
    store(descriptorSetLayouts_, layoutId, layout);
}

void VnDecoder::handleCreatePipelineLayout(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t layoutId = r.readU64();
    uint32_t setLayoutCount = r.readU32();

    std::vector<VkDescriptorSetLayout> setLayouts(setLayoutCount);
    for (uint32_t i = 0; i < setLayoutCount; i++) {
        uint64_t dsId = r.readU64();
        setLayouts[i] = lookup(descriptorSetLayouts_, dsId);
    }

    uint32_t pushRangeCount = r.readU32();
    std::vector<VkPushConstantRange> pushRanges(pushRangeCount);
    for (uint32_t i = 0; i < pushRangeCount; i++) {
        pushRanges[i].stageFlags = r.readU32();
        pushRanges[i].offset = r.readU32();
        pushRanges[i].size = r.readU32();
    }

    VkPipelineLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    info.setLayoutCount = setLayoutCount;
    info.pSetLayouts = setLayouts.data();
    info.pushConstantRangeCount = pushRangeCount;
    info.pPushConstantRanges = pushRanges.data();

    VkPipelineLayout layout;
    if (vkCreatePipelineLayout(device_, &info, nullptr, &layout) != VK_SUCCESS) {
        error_ = true;
        return;
    }
    store(pipelineLayouts_, layoutId, layout);
}

// --- GPU Resource handlers ---

static VkImageCreateInfo imageInfo(const bridge::ImageQuery& q) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = static_cast<VkImageType>(q.type);
    ci.format = static_cast<VkFormat>(q.format);
    ci.extent = {q.width, q.height, q.depth};
    ci.mipLevels = q.levels;
    ci.arrayLayers = q.layers;
    ci.samples = static_cast<VkSampleCountFlagBits>(q.samples);
    ci.tiling = static_cast<VkImageTiling>(q.tiling);
    ci.usage = q.usage;
    ci.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | q.flags;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    return ci;
}

void VnDecoder::handleCreateImage(VnStreamReader& r, uint32_t cmdSize) {
    uint64_t deviceId = r.readU64();
    uint64_t imageId = r.readU64();
    uint32_t imageType = r.readU32(), format = r.readU32();
    uint32_t w = r.readU32(), h = r.readU32(), d = r.readU32();
    uint32_t mipLevels = r.readU32(), arrayLayers = r.readU32(), samples = r.readU32();
    uint32_t tiling = r.readU32(), usage = r.readU32();
    // 8-byte header + two u64 + ten u32, then the optional flags word.
    uint32_t guestFlags = cmdSize >= 68 ? r.readU32() : 0;
    auto ci = imageInfo({0, 0, imageType, format, w, h, d, mipLevels, arrayLayers,
                         samples, tiling, usage, guestFlags});
    VkImage image;
    VkResult vr = vkCreateImage(device_, &ci, nullptr, &image);
    fprintf(stderr, "[Decoder] CreateImage: id=%llu %ux%u fmt=%u usage=0x%x mip=%u flags=0x%x result=%d\n",
            (unsigned long long)imageId, w, h, format, usage, mipLevels, ci.flags, (int)vr);
    if (vr != VK_SUCCESS) {
        recordVkError(vr, "CreateImage");
        error_ = true;
        return;
    }
    store(images_, imageId, image);
    if(getenv("VBOXGPU_VIDEO") && ci.imageType==VK_IMAGE_TYPE_2D && ci.samples==1 &&
       mipLevels==1 && ci.tiling==VK_IMAGE_TILING_OPTIMAL && d==1)
        freshImages[imageId]=ci;
    imageFormats_[imageId] = static_cast<VkFormat>(format);
    imageSizes_[imageId] = {w, h};
    if ((ci.format==VK_FORMAT_G8_B8R8_2PLANE_420_UNORM || ci.format==VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16)
        && ci.imageType==VK_IMAGE_TYPE_2D && ci.mipLevels==1 && (usage&VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        videoImages[imageId]={arrayLayers,false};
    imageLayouts_[imageId] = VK_IMAGE_LAYOUT_UNDEFINED; // newly created image starts in UNDEFINED
}

uint32_t VnDecoder_mapMemoryType(VkPhysicalDevice physDev, uint32_t icdType) {
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(physDev, &props);
    if (icdType == 0) {
        // Device-local: pick any DEVICE_LOCAL type
        for (uint32_t i = 0; i < props.memoryTypeCount; i++)
            if (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) return i;
        return 0;
    }
    // Host-visible: prefer HOST_VISIBLE + HOST_COHERENT + HOST_CACHED (system RAM, fast CPU writes).
    // Avoid DEVICE_LOCAL | HOST_VISIBLE (WC VRAM via BAR/ReBAR — slow memcpy without NT stores).
    const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    // Pass 1: HOST_VISIBLE + HOST_COHERENT + HOST_CACHED, no DEVICE_LOCAL
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        auto f = props.memoryTypes[i].propertyFlags;
        if ((f & wanted) == wanted && (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) &&
            !(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            fprintf(stderr, "[Alloc] HOST_VISIBLE memType=%u flags=0x%x (cached system RAM)\n", i, f);
            return i;
        }
    }
    // Pass 2: HOST_VISIBLE + HOST_COHERENT, no DEVICE_LOCAL (non-cached system RAM, still fast)
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        auto f = props.memoryTypes[i].propertyFlags;
        if ((f & wanted) == wanted && !(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            fprintf(stderr, "[Alloc] HOST_VISIBLE memType=%u flags=0x%x (system RAM)\n", i, f);
            return i;
        }
    }
    // Pass 3: any HOST_VISIBLE + HOST_COHERENT (may be WC VRAM)
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        auto f = props.memoryTypes[i].propertyFlags;
        if ((f & wanted) == wanted) {
            fprintf(stderr, "[Alloc] HOST_VISIBLE memType=%u flags=0x%x (fallback, may be WC VRAM)\n", i, f);
            return i;
        }
    }
    return 0;
}

bridge::ImageReply VnDecoder::queryImage(const bridge::ImageQuery& q) {
    bridge::ImageReply reply{bridge::queryImage, q.serial};
    const auto ci = imageInfo(q);
    VkImage image = VK_NULL_HANDLE;
    reply.result = vkCreateImage(device_, &ci, nullptr, &image);
    if (reply.result == VK_SUCCESS) {
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(device_, image, &req);
        vkDestroyImage(device_, image, nullptr);
        reply.size = req.size;
        reply.alignment = req.alignment;
        for (uint32_t i = 0; i < 2; ++i)
            if (req.memoryTypeBits & (1u << VnDecoder_mapMemoryType(physDevice_, i)))
                reply.types |= 1u << i;
        if (!reply.types) reply.result = VK_ERROR_FEATURE_NOT_PRESENT;
    }
    return reply;
}

void VnDecoder::handleAllocateMemory(VnStreamReader& r) {
    VnDecode_vkAllocateMemory a;
    vn_decode_vkAllocateMemory(&r, &a);

    uint32_t hostType = VnDecoder_mapMemoryType(physDevice_, a.pAllocateInfo_memoryTypeIndex);

    VkMemoryAllocateFlagsInfo allocFlags{};
    allocFlags.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    allocFlags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;

    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = &allocFlags;
    ai.allocationSize = a.pAllocateInfo_allocationSize;
    ai.memoryTypeIndex = hostType;

    VkDeviceMemory mem;
    VkResult vr = vkAllocateMemory(device_, &ai, nullptr, &mem);
    if (vr != VK_SUCCESS) {
        fprintf(stderr, "[Decoder] AllocMemory FAILED: id=%llu size=%llu\n",
                (unsigned long long)a.pMemory, (unsigned long long)a.pAllocateInfo_allocationSize);
        return;
    }
    store(deviceMemories_, a.pMemory, mem);
    memoryInfo_[a.pMemory] = {ai.allocationSize, hostType};
}

void VnDecoder::handleBindImageMemory(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t imageId = r.readU64();
    uint64_t memoryId = r.readU64();
    uint64_t offset = r.readU64();

    VkImage img = lookup(images_, imageId);
    VkDeviceMemory mem = lookup(deviceMemories_, memoryId);
    auto it = memoryInfo_.find(memoryId);
    if (!img || !mem || it == memoryInfo_.end()) {
        recordVkError(VK_ERROR_DEVICE_LOST, "missing image or memory");
        error_ = true;
        return;
    }
    VkMemoryRequirements reqs;
    vkGetImageMemoryRequirements(device_, img, &reqs);
    const auto& alloc = it->second;
    bool valid = offset % reqs.alignment == 0 && offset <= alloc.size &&
                 reqs.size <= alloc.size - offset && (reqs.memoryTypeBits & (1u << alloc.type));
    VkResult vr = valid ? vkBindImageMemory(device_, img, mem, offset) : VK_ERROR_DEVICE_LOST;
    if (vr != VK_SUCCESS) {
        recordVkError(vr, "BindImageMemory");
        error_ = true; // never record a clear or draw using an unbound image
    }
    if(vr==VK_SUCCESS && videoImages.count(imageId)) videoImages.at(imageId).bound=true;
    static int bindImageLog = 0;
    if (bindImageLog < 500 || vr != VK_SUCCESS) {
        fprintf(stderr, "[Decoder] BindImageMemory: img=%llu mem=%llu off=%llu reqSize=%llu reqAlign=%llu result=%d\n",
                (unsigned long long)imageId, (unsigned long long)memoryId,
                (unsigned long long)offset, (unsigned long long)reqs.size,
                (unsigned long long)reqs.alignment, (int)vr);
        bindImageLog++;
    }
}

// Only track the last write in each submitted command buffer. The player
// reuses a small ring of shared textures even when no new handle is opened.
void VnDecoder::traceAccess(const char* action,uint64_t id,bool view){
    if(!traceShares || traceCount>=256 || !id)return;
    if(view){
        auto it=sharedViews.find(id & ~(1ull<<63));
        if(it==sharedViews.end())return;
        id=it->second;
    }
    if(!externalOwners.count(id))return;
    ++traceCount;
    fprintf(stderr,"[Share] %s img=%llu present=%u\n",action,id,frameCounter_);
}

void VnDecoder::handleCreateImageView(VnStreamReader& r) {
    VnDecode_vkCreateImageView a;
    vn_decode_vkCreateImageView(&r, &a);

    freshImages.erase(a.pCreateInfo_image);
    VkImage img = lookup(images_, a.pCreateInfo_image);
    if (!img) {
        fprintf(stderr, "[Decoder] CreateImageView: SKIP id=%llu img=%llu NOT FOUND\n",
                (unsigned long long)a.pView, (unsigned long long)a.pCreateInfo_image);
        return;
    }

    VkImageViewCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ci.flags = a.pCreateInfo_flags;
    ci.image = img;
    ci.viewType = static_cast<VkImageViewType>(a.pCreateInfo_viewType);
    ci.format = static_cast<VkFormat>(a.pCreateInfo_format);
    ci.components = {static_cast<VkComponentSwizzle>(a.pCreateInfo_components_r),
                     static_cast<VkComponentSwizzle>(a.pCreateInfo_components_g),
                     static_cast<VkComponentSwizzle>(a.pCreateInfo_components_b),
                     static_cast<VkComponentSwizzle>(a.pCreateInfo_components_a)};
    ci.subresourceRange = {a.pCreateInfo_subresourceRange_aspectMask,
                           a.pCreateInfo_subresourceRange_baseMipLevel,
                           a.pCreateInfo_subresourceRange_levelCount,
                           a.pCreateInfo_subresourceRange_baseArrayLayer,
                           a.pCreateInfo_subresourceRange_layerCount};

    VkImageView view;
    VkResult vr = vkCreateImageView(device_, &ci, nullptr, &view);
    fprintf(stderr, "[Decoder] CreateImageView: id=%llu img=%llu fmt=%u type=%u swiz=(%u,%u,%u,%u) result=%d view=%p\n",
            (unsigned long long)a.pView, (unsigned long long)a.pCreateInfo_image,
            a.pCreateInfo_format, a.pCreateInfo_viewType,
            a.pCreateInfo_components_r, a.pCreateInfo_components_g,
            a.pCreateInfo_components_b, a.pCreateInfo_components_a,
            (int)vr, (void*)view);
    if (vr != VK_SUCCESS) return;
    store(imageViews_, a.pView, view);
    if (scopedSwapImages && (a.pCreateInfo_image & 0xfff00000ull) == 0xfff00000ull)
        swapViewImages[a.pView] = a.pCreateInfo_image;
    if((traceShares && traceCount<256) && externalOwners.count(a.pCreateInfo_image))
        sharedViews[a.pView]=a.pCreateInfo_image;
}

void VnDecoder::handleCreateSampler(VnStreamReader& r) {
    VnDecode_vkCreateSampler a;
    vn_decode_vkCreateSampler(&r, &a);

    VkSamplerCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    ci.flags = a.pCreateInfo_flags;
    ci.magFilter = static_cast<VkFilter>(a.pCreateInfo_magFilter);
    ci.minFilter = static_cast<VkFilter>(a.pCreateInfo_minFilter);
    ci.mipmapMode = static_cast<VkSamplerMipmapMode>(a.pCreateInfo_mipmapMode);
    ci.addressModeU = static_cast<VkSamplerAddressMode>(a.pCreateInfo_addressModeU);
    ci.addressModeV = static_cast<VkSamplerAddressMode>(a.pCreateInfo_addressModeV);
    ci.addressModeW = static_cast<VkSamplerAddressMode>(a.pCreateInfo_addressModeW);
    ci.mipLodBias = a.pCreateInfo_mipLodBias;
    ci.anisotropyEnable = a.pCreateInfo_anisotropyEnable;
    ci.maxAnisotropy = a.pCreateInfo_maxAnisotropy;
    ci.compareEnable = a.pCreateInfo_compareEnable;
    ci.compareOp = static_cast<VkCompareOp>(a.pCreateInfo_compareOp);
    ci.minLod = a.pCreateInfo_minLod;
    ci.maxLod = a.pCreateInfo_maxLod;
    ci.borderColor = static_cast<VkBorderColor>(a.pCreateInfo_borderColor);
    ci.unnormalizedCoordinates = a.pCreateInfo_unnormalizedCoordinates;

    VkSampler sampler;
    VkResult vr = vkCreateSampler(device_, &ci, nullptr, &sampler);
    if (vr != VK_SUCCESS) return;
    store(samplers_, a.pSampler, sampler);
}

void VnDecoder::handleCreateDescriptorPool(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t poolId = r.readU64();
    uint32_t flags = r.readU32(), maxSets = r.readU32(), poolSizeCount = r.readU32();

    std::vector<VkDescriptorPoolSize> sizes(poolSizeCount);
    for (uint32_t i = 0; i < poolSizeCount; i++) {
        sizes[i].type = static_cast<VkDescriptorType>(r.readU32());
        sizes[i].descriptorCount = r.readU32();
    }

    VkDescriptorPoolCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    ci.flags = flags;
    ci.maxSets = maxSets;
    ci.poolSizeCount = poolSizeCount;
    ci.pPoolSizes = sizes.data();

    VkDescriptorPool pool;
    VkResult vr = vkCreateDescriptorPool(device_, &ci, nullptr, &pool);
    if (vr != VK_SUCCESS) return;
    store(descriptorPools_, poolId, pool);
}

void VnDecoder::handleAllocateDescriptorSets(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t poolId = r.readU64();
    uint32_t setCount = r.readU32();

    VkDescriptorPool pool = lookup(descriptorPools_, poolId);
    if (!setCount) return;
    std::vector<VkDescriptorSetLayout> layouts(setCount);
    std::vector<uint64_t> setIds(setCount);
    bool valid = pool != VK_NULL_HANDLE;
    for (uint32_t i = 0; i < setCount; i++) {
        uint64_t layoutId = r.readU64();
        setIds[i] = r.readU64();
        layouts[i] = lookup(descriptorSetLayouts_, layoutId);
        valid = valid && layouts[i] != VK_NULL_HANDLE;
    }
    // Each allocation ends its command batch.
    allocation_ = {bridge::alloc, VK_ERROR_DEVICE_LOST, setIds.front()};
    if (!valid) {
        fprintf(stderr, "[Alloc] missing pool/layout for set=%llu\n", setIds.front());
        return;
    }
    VkDescriptorSetAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = pool;
    ai.descriptorSetCount = setCount;
    ai.pSetLayouts = layouts.data();

    std::vector<VkDescriptorSet> sets(setCount);
    ++allocationCalls_;
    // Test only. Count per session and fail exactly the selected call.
    const char* fault = getenv("VBOXGPU_FAIL_ALLOC_AT");
    bool inject = fault && allocationCalls_ == strtoull(fault, nullptr, 10);
    VkResult vr = inject ? VK_ERROR_OUT_OF_POOL_MEMORY
                         : vkAllocateDescriptorSets(device_, &ai, sets.data());
    allocation_.result = vr;
    if (fault)
        fprintf(stderr, "[Alloc] call=%llu pool=%llu set=%llu result=%d injected=%d\n",
                allocationCalls_, poolId, setIds.front(), int(vr), int(inject));
    if (vr != VK_SUCCESS) {
        fprintf(stderr, "[Decoder] AllocDescSets FAILED: result=%d\n", (int)vr);
        return;
    }
    for (uint32_t i = 0; i < setCount; i++) {
        store(descriptorSets_, setIds[i], sets[i]);
        descSetPool_[setIds[i]] = poolId;
    }
}

static bool isBufferDescriptorType(VkDescriptorType type) {
    return type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
           type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
           type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
           type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

void VnDecoder::handleUpdateDescriptorSets(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint32_t writeCount = r.readU32();

    std::vector<VkWriteDescriptorSet> writes(writeCount);
    std::vector<std::vector<VkDescriptorImageInfo>> allImageInfos(writeCount);
    std::vector<std::vector<VkDescriptorBufferInfo>> allBufferInfos(writeCount);

    for (uint32_t i = 0; i < writeCount; i++) {
        uint64_t dstSetId = r.readU64();
        uint32_t dstBinding = r.readU32(), dstArrayElem = r.readU32();
        uint32_t descCount = r.readU32(), descType = r.readU32();

        allImageInfos[i].resize(descCount);
        allBufferInfos[i].resize(descCount);
        for (uint32_t j = 0; j < descCount; j++) {
            uint64_t samId = r.readU64(), ivId = r.readU64();
            uint32_t imgLayout = r.readU32();
            uint64_t bufId = r.readU64(), bufOff = r.readU64(), bufRange = r.readU64();
            allImageInfos[i][j].sampler = lookup(samplers_, samId);
            if(traceShares)traceAccess("descriptor",ivId);
            allImageInfos[i][j].imageView = lookup(imageViews_, ivId);
            allImageInfos[i][j].imageLayout = static_cast<VkImageLayout>(imgLayout);
            allBufferInfos[i][j].buffer = lookup(buffers_, bufId);
            allBufferInfos[i][j].offset = bufOff;
            allBufferInfos[i][j].range = bufRange;
            // DIAG: check for NULL handles
            if (descType == 0 && samId != 0 && !allImageInfos[i][j].sampler) {
                fprintf(stderr, "[WARN] NULL sampler lookup! samId=%llu arr=%u\n",
                        (unsigned long long)samId, dstArrayElem + j);
            }
            if ((descType == 2 || descType == 1) && ivId != 0 && !allImageInfos[i][j].imageView) {
                fprintf(stderr, "[WARN] NULL imageView lookup! ivId=%llu\n",
                        (unsigned long long)ivId);
            }
            static int descLog = 0;
            if (descLog < 200) {
                fprintf(stderr, "[Decoder] DescBind: dstSet=%llu bind=%u arr=%u type=%u iv=%llu sam=%llu\n",
                        (unsigned long long)dstSetId, dstBinding, dstArrayElem + j,
                        descType, (unsigned long long)ivId, (unsigned long long)samId);
                descLog++;
            }
        }

        VkDescriptorType dt = static_cast<VkDescriptorType>(descType);
        writes[i] = {};
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = lookup(descriptorSets_, dstSetId);
        writes[i].dstBinding = dstBinding;
        writes[i].dstArrayElement = dstArrayElem;
        writes[i].descriptorCount = descCount;
        writes[i].descriptorType = dt;
        if (isBufferDescriptorType(dt)) {
            writes[i].pBufferInfo = allBufferInfos[i].data();
        } else {
            writes[i].pImageInfo = allImageInfos[i].data();
        }
    }

    // Defensive: filter out writes whose dstSet didn't get allocated (e.g. pool
    // exhausted from a previous AllocateDescriptorSets call). Passing a null
    // VkDescriptorSet to the driver hard-crashes NVIDIA's vkUpdateDescriptorSets.
    uint32_t validCount = 0;
    for (uint32_t i = 0; i < writeCount; i++) {
        if (writes[i].dstSet != VK_NULL_HANDLE) {
            if (validCount != i) writes[validCount] = writes[i];
            validCount++;
        } else {
            static int nullDstLog = 0;
            if (nullDstLog < 10) {
                fprintf(stderr, "[Decoder] UpdateDescSets: SKIP null dstSet (write %u/%u)\n", i, writeCount);
                nullDstLog++;
            }
        }
    }
    if (validCount > 0)
        vkUpdateDescriptorSets(device_, validCount, writes.data(), 0, nullptr);
}

void VnDecoder::handleCmdBindDescriptorSets(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t bindPoint = r.readU32();
    uint64_t layoutId = r.readU64();
    uint32_t firstSet = r.readU32(), setCount = r.readU32();

    std::vector<VkDescriptorSet> sets(setCount);
    std::vector<uint64_t> setIds(setCount); // track guest IDs for debug
    for (uint32_t i = 0; i < setCount; i++) {
        uint64_t setId = r.readU64();
        setIds[i] = setId;
        sets[i] = lookup(descriptorSets_, setId);
    }
    uint32_t dynOffCount = r.readU32();
    std::vector<uint32_t> dynOffs(dynOffCount);
    for (uint32_t i = 0; i < dynOffCount; i++) dynOffs[i] = r.readU32();

    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkPipelineLayout layout = lookup(pipelineLayouts_, layoutId);
    if (!cb || !layout) return;

    // Defensive: if any descriptor set in the range is null (pool exhaustion or
    // earlier lookup failure), skip the bind entirely — passing a null set to
    // vkCmdBindDescriptorSets hard-crashes the NVIDIA driver.
    for (uint32_t i = 0; i < setCount; i++) {
        if (sets[i] == VK_NULL_HANDLE) {
            static int nullBindLog = 0;
            if (nullBindLog < 10) {
                fprintf(stderr, "[Decoder] BindDescSets: SKIP null set at index %u (setId=%llu count=%u)\n",
                        i, (unsigned long long)setIds[i], setCount);
                nullBindLog++;
            }
            return;
        }
    }

    // Log descriptor set bindings (startup only — hot path, keep quiet)
    static int dsLog = 0;
    if (dsLog < 5) {
        fprintf(stderr, "[Decoder] BindDescSets: cb=%llu bp=%u first=%u count=%u\n",
                (unsigned long long)cbId, bindPoint, firstSet, setCount);
        dsLog++;
    }
    vkCmdBindDescriptorSets(cb, static_cast<VkPipelineBindPoint>(bindPoint), layout,
        firstSet, setCount, sets.data(), dynOffCount, dynOffs.data());
}

void VnDecoder::handleCmdPushDescriptorSet(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t bindPoint = r.readU32();
    uint64_t layoutId = r.readU64();
    uint32_t set = r.readU32();
    uint32_t writeCount = r.readU32();

    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkPipelineLayout layout = lookup(pipelineLayouts_, layoutId);

    std::vector<VkWriteDescriptorSet> writes(writeCount);
    std::vector<std::vector<VkDescriptorImageInfo>> allImageInfos(writeCount);
    std::vector<std::vector<VkDescriptorBufferInfo>> allBufferInfos(writeCount);

    for (uint32_t i = 0; i < writeCount; i++) {
        uint32_t binding = r.readU32();
        uint32_t descCount = r.readU32();
        uint32_t descType = r.readU32();

        allImageInfos[i].resize(descCount);
        allBufferInfos[i].resize(descCount);
        for (uint32_t j = 0; j < descCount; j++) {
            uint64_t samId = r.readU64();
            uint64_t ivId = r.readU64();
            uint32_t imgLayout = r.readU32();
            uint64_t bufId = r.readU64();
            uint64_t bufOff = r.readU64();
            uint64_t bufRange = r.readU64();
            allImageInfos[i][j].sampler = lookup(samplers_, samId);
            if(traceShares)traceAccess("descriptor",ivId);
            allImageInfos[i][j].imageView = lookup(imageViews_, ivId);
            allImageInfos[i][j].imageLayout = static_cast<VkImageLayout>(imgLayout);
            allBufferInfos[i][j].buffer = lookup(buffers_, bufId);
            allBufferInfos[i][j].offset = bufOff;
            allBufferInfos[i][j].range = bufRange;
        }

        VkDescriptorType dt = static_cast<VkDescriptorType>(descType);
        writes[i] = {};
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = binding;
        writes[i].descriptorCount = descCount;
        writes[i].descriptorType = dt;
        if (isBufferDescriptorType(dt)) {
            writes[i].pBufferInfo = allBufferInfos[i].data();
        } else {
            writes[i].pImageInfo = allImageInfos[i].data();
        }
    }

    static int pushLog = 0;
    if (pushLog < 5)
        fprintf(stderr, "[Decoder] PushDescSet: cb=%p layout=%p set=%u writes=%u\n",
                (void*)cb, (void*)layout, set, writeCount);
    pushLog++;

    if (!cb || !layout) return;

    // Use VK_KHR_push_descriptor
    static PFN_vkCmdPushDescriptorSetKHR pfnPush = nullptr;
    if (!pfnPush) {
        pfnPush = (PFN_vkCmdPushDescriptorSetKHR)
            vkGetDeviceProcAddr(device_, "vkCmdPushDescriptorSetKHR");
    }
    if (pfnPush) {
        pfnPush(cb, static_cast<VkPipelineBindPoint>(bindPoint), layout,
                set, writeCount, writes.data());
    }
}

void VnDecoder::handleCreateBuffer(VnStreamReader& r) {
    VnDecode_vkCreateBuffer a;
    vn_decode_vkCreateBuffer(&r, &a);

    uint32_t usage = a.pCreateInfo_usage;
    VkDeviceSize size = a.pCreateInfo_size;
    uint64_t guestId = a.pBuffer;

    bufferUsageFlags_[guestId] = usage;
    downloadBufferSizes[guestId] = size;

    VkBufferCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.flags = a.pCreateInfo_flags;
    ci.size = size;
    ci.usage = usage;
    ci.sharingMode = static_cast<VkSharingMode>(a.pCreateInfo_sharingMode);
    ci.queueFamilyIndexCount = a.pCreateInfo_queueFamilyIndexCount;
    ci.pQueueFamilyIndices = a.pCreateInfo_pQueueFamilyIndices.data();

    VkBuffer buffer;
    VkResult vr = vkCreateBuffer(device_, &ci, nullptr, &buffer);
    if (vr != VK_SUCCESS) {
        fprintf(stderr, "[Decoder] CreateBuffer FAILED: id=%llu size=%llu usage=0x%x\n",
                (unsigned long long)guestId, (unsigned long long)size, usage);
        return;
    }
    store(buffers_, guestId, buffer);
}

void VnDecoder::handleBindBufferMemory(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t bufferId = r.readU64();
    uint64_t memoryId = r.readU64();
    uint64_t offset = r.readU64();
    (void)deviceId;

    VkBuffer buf = lookup(buffers_, bufferId);
    VkDeviceMemory mem = lookup(deviceMemories_, memoryId);
    if (!buf || !mem) return;

    VkResult vr = vkBindBufferMemory(device_, buf, mem, offset);
    bufferBindings_[bufferId] = {memoryId, offset};

    // Auto-BDA: if buffer has SHADER_DEVICE_ADDRESS_BIT, proactively query and return.
    // Also record memoryId for BDA whitelist — only these memories need BDA patching.
    if (vr == VK_SUCCESS) {
        auto uit = bufferUsageFlags_.find(bufferId);
        if (uit != bufferUsageFlags_.end() &&
            (uit->second & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)) {
            bdaMemoryIds_.insert(memoryId);
            VkBufferDeviceAddressInfo bdaInfo{};
            bdaInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
            bdaInfo.buffer = buf;
            VkDeviceAddress addr = vkGetBufferDeviceAddress(device_, &bdaInfo);
            pendingBdaResults_.push_back({bufferId, addr});
            // Track for replay BDA patching: buf → replay GPU address
            replayBdaByBufferId_[bufferId] = (uint64_t)addr;
        }
    }
}

void VnDecoder::handleCmdClearAttachments(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t attachCount = r.readU32();
    std::vector<VkClearAttachment> attachments(attachCount);
    for (uint32_t i = 0; i < attachCount; i++) {
        attachments[i].aspectMask = r.readU32();
        attachments[i].colorAttachment = r.readU32();
        attachments[i].clearValue.color.float32[0] = r.readF32();
        attachments[i].clearValue.color.float32[1] = r.readF32();
        attachments[i].clearValue.color.float32[2] = r.readF32();
        attachments[i].clearValue.color.float32[3] = r.readF32();
    }
    uint32_t rectCount = r.readU32();
    std::vector<VkClearRect> rects(rectCount);
    for (uint32_t i = 0; i < rectCount; i++) {
        rects[i].rect.offset.x = (int32_t)r.readU32();
        rects[i].rect.offset.y = (int32_t)r.readU32();
        rects[i].rect.extent.width = r.readU32();
        rects[i].rect.extent.height = r.readU32();
        rects[i].baseArrayLayer = r.readU32();
        rects[i].layerCount = r.readU32();
    }
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (!cb || !cbIsSwapchain_.count(cbId)) return;
    vkCmdClearAttachments(cb, attachCount, attachments.data(), rectCount, rects.data());
}

void VnDecoder::handleCmdClearImage(VnStreamReader& r, uint32_t size, bool depthStencil) {
    if (size < 44 || size - 8 > r.remaining()) { error_ = true; return; }
    VkCommandBuffer cb = lookup(commandBuffers_, r.readU64());
    VkImage img = lookup(images_, r.readU64());
    auto layout = static_cast<VkImageLayout>(r.readU32());
    VkClearValue value{};
    r.readBytes(&value, sizeof(value));
    if (!cb || !img) { error_ = true; return; }
    if (size == 44 && !depthStencil) { // older color-only recordings
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, img, layout, &value.color, 1, &range);
        return;
    }
    if (size < 48) { error_ = true; return; }
    uint32_t count = r.readU32();
    if (!count || uint64_t(count) * 20 != size - 48) { error_ = true; return; }
    std::vector<VkImageSubresourceRange> ranges(count);
    for (auto& range : ranges)
        range = {r.readU32(), r.readU32(), r.readU32(), r.readU32(), r.readU32()};
    if (depthStencil)
        vkCmdClearDepthStencilImage(cb, img, layout, &value.depthStencil, count, ranges.data());
    else
        vkCmdClearColorImage(cb, img, layout, &value.color, count, ranges.data());
}

// ── Destroy / Free handlers ──────────────────────────────────────────────────
// All follow the same pattern: read [device:u64][object:u64], destroy, erase from map.

#define IMPL_DESTROY(HandlerName, VkType, vkDestroyFn, mapName) \
void VnDecoder::HandlerName(VnStreamReader& r) { \
    uint64_t deviceId = r.readU64(); \
    uint64_t objId = r.readU64(); \
    (void)deviceId; \
    VkType obj = lookup(mapName, objId); \
    if (obj) { \
        mapName.erase(objId); \
        pendingDestroys_.push_back([this, obj]() { vkDestroyFn(device_, obj, nullptr); }); \
    } \
}

void VnDecoder::handleDestroyBuffer(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t objId = r.readU64();
    (void)deviceId;
    VkBuffer obj = lookup(buffers_, objId);
    if (obj) {
        buffers_.erase(objId);
        bufferUsageFlags_.erase(objId);
        downloadBufferSizes.erase(objId);
        bufferBindings_.erase(objId);
        pendingDestroys_.push_back([this, obj]() { vkDestroyBuffer(device_, obj, nullptr); });
    }
}
// Swapchain images (sentinel 0xFFF00000+i) must not be destroyed individually
void VnDecoder::handleDestroyImage(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t objId = r.readU64();
    (void)deviceId;
    if ((objId & 0xFFF00000ull) == 0xFFF00000ull) {
        images_.erase(objId);
        imageFormats_.erase(objId);
        imageSizes_.erase(objId);
        videoImages.erase(objId);
        imageLayouts_.erase(objId);
        return;
    }
    VkImage obj = lookup(images_, objId);
    if (obj) {
        images_.erase(objId);
        imageFormats_.erase(objId);
        imageSizes_.erase(objId);
        videoImages.erase(objId);
        imageLayouts_.erase(objId);
        freshImages.erase(objId);
        std::shared_ptr<void> external;
        auto it=externalOwners.find(objId);
        if(it!=externalOwners.end()){ external=std::move(it->second);externalOwners.erase(it); }
        pendingDestroys_.push_back([this, obj,external]() { vkDestroyImage(device_, obj, nullptr); });
    }
}
void VnDecoder::handleDestroyImageView(VnStreamReader& r){
    r.readU64();
    auto id=r.readU64();
    auto view=lookup(imageViews_,id);
    if(!view)return;
    imageViews_.erase(id);
    sharedViews.erase(id);
    swapViewImages.erase(id);
    pendingDestroys_.push_back([this,view](){vkDestroyImageView(device_,view,nullptr);});
}
IMPL_DESTROY(handleDestroyShaderModule,        VkShaderModule,        vkDestroyShaderModule,        shaderModules_)
IMPL_DESTROY(handleDestroyPipeline,            VkPipeline,            vkDestroyPipeline,            pipelines_)
IMPL_DESTROY(handleDestroyPipelineLayout,      VkPipelineLayout,      vkDestroyPipelineLayout,      pipelineLayouts_)
IMPL_DESTROY(handleDestroyRenderPass,          VkRenderPass,          vkDestroyRenderPass,          renderPasses_)
IMPL_DESTROY(handleDestroyFramebuffer,         VkFramebuffer,         vkDestroyFramebuffer,         framebuffers_)
IMPL_DESTROY(handleDestroyCommandPool,         VkCommandPool,         vkDestroyCommandPool,         commandPools_)
IMPL_DESTROY(handleDestroySampler,             VkSampler,             vkDestroySampler,             samplers_)
void VnDecoder::handleDestroyDescriptorPool(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t objId = r.readU64();
    (void)deviceId;
    VkDescriptorPool pool = lookup(descriptorPools_, objId);
    if (pool) {
        descriptorPools_.erase(objId);
        // Erase all descriptor sets allocated from this pool
        for (auto it = descSetPool_.begin(); it != descSetPool_.end(); ) {
            if (it->second == objId) {
                descriptorSets_.erase(it->first);
                it = descSetPool_.erase(it);
            } else {
                ++it;
            }
        }
        pendingDestroys_.push_back([this, pool]() { vkDestroyDescriptorPool(device_, pool, nullptr); });
    }
}
IMPL_DESTROY(handleDestroyDescriptorSetLayout, VkDescriptorSetLayout, vkDestroyDescriptorSetLayout, descriptorSetLayouts_)
IMPL_DESTROY(handleDestroyFence,               VkFence,               vkDestroyFence,               fences_)
IMPL_DESTROY(handleDestroySemaphore,           VkSemaphore,           vkDestroySemaphore,           semaphores_)

void VnDecoder::handleFreeMemory(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t memId = r.readU64();
    (void)deviceId;
    VkDeviceMemory mem = lookup(deviceMemories_, memId);
    if (mem) {
        deviceMemories_.erase(memId);
        memoryInfo_.erase(memId);
        // Unmap persistent map before freeing (must unmap before vkFreeMemory).
        auto mapIt = persistentMaps_.find(memId);
        if (mapIt != persistentMaps_.end()) {
            vkUnmapMemory(device_, mem);
            persistentMaps_.erase(mapIt);
        }
        bdaMemoryIds_.erase(memId);
        pendingDestroys_.push_back([this, mem]() { vkFreeMemory(device_, mem, nullptr); });
    }
}

#undef IMPL_DESTROY

void VnDecoder::handleWriteMemory(VnStreamReader& r) {
    uint64_t memId = r.readU64();
    uint64_t offset = r.readU64();
    // DIAG: check if video texture memory receives WriteMemory
    if (memId == 97) {
        static int wm97 = 0;
        if (wm97++ < 5)
            fprintf(stderr, "[DIAG] WriteMemory to mem=97! off=%llu\n", (unsigned long long)offset);
    }
    uint32_t size = r.readU32();

    // Wait for the previous batch's GPU work before overwriting GPU-visible memory.
    // Only done once per batch (on the first WriteMemory). Subsequent WriteMemory
    // calls in the same batch are already safe since the GPU hasn't started yet.
    // In most cases the fence is already signaled (TCP round-trip gives GPU time),
    // so this wait is effectively free and only blocks when GPU is truly behind.
    if (lastBatchWaitPending_ && lastBatchFence_ != VK_NULL_HANDLE) {
        auto _fenceT0 = rtNowUs();
        VkResult wr = vkWaitForFences(device_, 1, &lastBatchFence_, VK_TRUE, 5000000000ULL);
        auto _fenceMs = (rtNowUs() - _fenceT0) / 1000.0;
        if (_fenceMs > 1.0 || wr != VK_SUCCESS)
            fprintf(stderr, "[Decoder] batchFenceWait: %.2fms result=%d\n", _fenceMs, (int)wr);
        recordVkError(wr, "batchFenceWait");
        lastBatchWaitPending_ = false;
    }

    VkDeviceMemory mem = lookup(deviceMemories_, memId);
    if (!mem) {
        r.skip(size);
        return;
    }

    // Persistent mapping: keep memory mapped across WriteMemory calls to avoid
    // vkMapMemory/vkUnmapMemory overhead (was the dominant cost at ~34MB/s for 45MB batches).
    void* basePtr = nullptr;
    auto mapIt = persistentMaps_.find(memId);
    if (mapIt != persistentMaps_.end()) {
        basePtr = mapIt->second;
    } else {
        VkResult vr = vkMapMemory(device_, mem, 0, VK_WHOLE_SIZE, 0, &basePtr);
        if (vr != VK_SUCCESS) {
            r.skip(size);
            fprintf(stderr, "[Decoder] WriteMemory: MapMemory failed for mem=%llu result=%d\n",
                    (unsigned long long)memId, (int)vr);
            return;
        }
        persistentMaps_[memId] = basePtr;
    }
    auto* mapped = static_cast<uint8_t*>(basePtr) + offset;
    r.readBytes(mapped, size);  // sync copy — no batch buffer pointer stored
    // BDA patching: skip entirely when all addresses are identity (live==replay, local run).
    // Otherwise only scan memory that has BDA buffers bound (bdaMemoryIds_ whitelist).
    if (!liveBdaToReplayBda_.empty() && !bdaAllIdentical_ && bdaMemoryIds_.count(memId)) {
        if (size >= kAsyncBdaPatchThreshold) {
            enqueueBdaPatch(mapped, size);
        } else {
            for (uint32_t k = 0; k + 8 <= size; k += 8) {
                uint64_t v; memcpy(&v, mapped + k, 8);
                auto it = liveBdaToReplayBda_.find(v);
                if (it != liveBdaToReplayBda_.end()) memcpy(mapped + k, &it->second, 8);
            }
        }
    }
}

// Strip pipeline stage bits that require device features the Host GPU may not
// have enabled.  This is a defensive filter — the ICD should not report these
// features, but old command recordings or edge cases might still have them.
static uint32_t sanitizePipelineStageFlags(uint32_t flags) {
    // ICD now advertises geometryShader=TRUE and tessellationShader=TRUE,
    // so DXVK may legitimately emit those stage bits — do not strip them.
    // Only guard against a fully-zero mask (shouldn't happen, but be safe).
    if (flags == 0)
        flags = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    return flags;
}

void VnDecoder::handleCmdPipelineBarrier(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t srcStage = sanitizePipelineStageFlags(r.readU32());
    uint32_t dstStage = sanitizePipelineStageFlags(r.readU32());
    uint32_t imageBarrierCount = r.readU32();
    const auto imageBytes = uint64_t(imageBarrierCount) * 32;
    if (r.remaining() != imageBytes && r.remaining() != imageBytes + 16) {
        error_ = true;
        return;
    }

    VkCommandBuffer cb = lookup(commandBuffers_, cbId);

    std::vector<VkImageMemoryBarrier> barriers(imageBarrierCount);
    for (uint32_t i = 0; i < imageBarrierCount; i++) {
        uint64_t imgId = r.readU64();
        uint32_t oldLayout = r.readU32(), newLayout = r.readU32();
        uint32_t srcAccess = r.readU32(), dstAccess = r.readU32();

        barriers[i] = {};
        barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barriers[i].srcAccessMask = srcAccess;
        barriers[i].dstAccessMask = dstAccess;
        // Trust DXVK's layout tracking — it correctly knows the GPU execution order.
        // Host-side stream-order tracking was unreliable: CBs may appear in stream
        // in a different order than they execute on GPU (e.g., init barrier CBs
        // recorded after main CB in stream, but submitted first on GPU).
        imageLayouts_[imgId] = static_cast<VkImageLayout>(newLayout);
        barriers[i].oldLayout = static_cast<VkImageLayout>(oldLayout);
        barriers[i].newLayout = static_cast<VkImageLayout>(newLayout);
        barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[i].image = lookup(images_, imgId);
        // Determine correct aspect mask from image format
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        auto fmtIt = imageFormats_.find(imgId);
        if (fmtIt != imageFormats_.end()) {
            VkFormat fmt = fmtIt->second;
            if (fmt >= VK_FORMAT_D16_UNORM && fmt <= VK_FORMAT_D32_SFLOAT_S8_UINT) {
                aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
                if (fmt == VK_FORMAT_D16_UNORM_S8_UINT || fmt == VK_FORMAT_D24_UNORM_S8_UINT ||
                    fmt == VK_FORMAT_D32_SFLOAT_S8_UINT)
                    aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
            }
        }
        if (!scopedSwapImages && !barriers[i].image && (imgId & 0xFFF00000ull) == 0xFFF00000ull) {
            HostSwapchain* sc = getFirstSwapchain();
            uint32_t swapchainIndex = static_cast<uint32_t>(imgId - 0xFFF00000ull);
            if (sc && swapchainIndex < sc->images.size()) {
                barriers[i].image = sc->images[swapchainIndex];
                aspect = VK_IMAGE_ASPECT_COLOR_BIT;
            }
        }
        uint32_t baseMip = r.readU32();
        uint32_t levelCount = r.readU32();
        barriers[i].subresourceRange = { aspect, baseMip, levelCount, 0, VK_REMAINING_ARRAY_LAYERS };

        // If image not found in our map, it might be a swapchain image — skip
        if (!barriers[i].image) {
            // Swapchain image IDs are 0xFFF00000+i sentinel values — don't barrier them here
            continue;
        }
    }

    if (!cb) return;

    // Filter out barriers with null images
    std::vector<VkImageMemoryBarrier> validBarriers;
    for (uint32_t i = 0; i < barriers.size(); i++) {
        if (barriers[i].image) {
            validBarriers.push_back(barriers[i]);
        } else {
            static int nullBarrierLog = 0;
            if (nullBarrierLog < 20) {
                nullBarrierLog++;
                fprintf(stderr, "[Decoder] Barrier SKIP: null image (barrier %u/%u layout %u->%u)\n",
                        i, imageBarrierCount, barriers[i].oldLayout, barriers[i].newLayout);
            }
        }
    }

    VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    uint32_t memoryCount = 0;
    VkDependencyFlags flags = 0;
    if (r.remaining()) {
        memoryCount = r.readU32() ? 1u : 0u;
        memory.srcAccessMask = r.readU32();
        memory.dstAccessMask = r.readU32();
        flags = r.readU32() & VK_DEPENDENCY_BY_REGION_BIT;
    }
    if (memoryCount || !validBarriers.empty()) {
        vkCmdPipelineBarrier(cb, srcStage, dstStage, flags,
            memoryCount, memoryCount ? &memory : nullptr, 0, nullptr,
            (uint32_t)validBarriers.size(), validBarriers.data());
    }
}

void VnDecoder::handleCreateGraphicsPipeline(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t pipelineId = r.readU64();
    uint64_t renderPassId = r.readU64();
    uint64_t layoutId = r.readU64();
    uint64_t vertModuleId = r.readU64();
    uint64_t fragModuleId = r.readU64();
    uint32_t vpWidth = r.readU32();
    uint32_t vpHeight = r.readU32();
    uint32_t colorFmt = r.readU32(); // 0 = use renderPass, nonzero = dynamic rendering format

    VkShaderModule vertMod = lookup(shaderModules_, vertModuleId);
    VkShaderModule fragMod = lookup(shaderModules_, fragModuleId);
    bool dynamicRendering = (renderPassId == 0 && colorFmt != 0);

    fprintf(stderr, "[Decoder] CreatePipeline: id=%u rp=%u vert->%p frag->%p %ux%u dynRender=%d fmt=%u\n",
            (unsigned)pipelineId, (unsigned)renderPassId,
            (void*)vertMod, (void*)fragMod, vpWidth, vpHeight,
            (int)dynamicRendering, colorFmt);

    fprintf(stderr, "[Decoder] CreatePipeline DETAIL: dynRendering=%d colorFmt=%u vpW=%u vpH=%u vertMod=%p fragMod=%p\n",
            (int)dynamicRendering, colorFmt, vpWidth, vpHeight, (void*)vertMod, (void*)fragMod);
    fflush(stderr);

    if (!vertMod || !fragMod) {
        fprintf(stderr, "[Decoder] CreatePipeline: missing shader, skipping\n");
        store(pipelines_, pipelineId, (VkPipeline)VK_NULL_HANDLE);
        return;
    }
    if (!dynamicRendering && !lookup(renderPasses_, renderPassId)) {
        fprintf(stderr, "[Decoder] CreatePipeline: missing renderpass, skipping\n");
        store(pipelines_, pipelineId, (VkPipeline)VK_NULL_HANDLE);
        return;
    }

    // Use swapchain extent for viewport/scissor instead of DXVK's garbage values.
    // DXVK uses dynamic viewport state; the values in pipeline create info are uninitialized.
    uint32_t realW = vpWidth, realH = vpHeight;
    HostSwapchain* scVP = getFirstSwapchain();
    if (scVP && (vpWidth > scVP->extent.width || vpHeight > scVP->extent.height || vpWidth == 0 || vpHeight == 0)) {
        realW = scVP->extent.width;
        realH = scVP->extent.height;
    }

    // Read vertex input state (appended after colorFmt in the command)
    std::vector<VkVertexInputBindingDescription> vtxBindings;
    std::vector<VkVertexInputAttributeDescription> vtxAttrs;
    if (r.remaining() >= 4) {  // backward compat: old streams have no vertex input
        uint32_t bindingCount = r.readU32();
        vtxBindings.resize(bindingCount);
        for (uint32_t i = 0; i < bindingCount; i++) {
            vtxBindings[i].binding = r.readU32();
            vtxBindings[i].stride = r.readU32();
            vtxBindings[i].inputRate = static_cast<VkVertexInputRate>(r.readU32());
        }
        uint32_t attrCount = r.readU32();
        vtxAttrs.resize(attrCount);
        for (uint32_t i = 0; i < attrCount; i++) {
            vtxAttrs[i].location = r.readU32();
            vtxAttrs[i].binding = r.readU32();
            vtxAttrs[i].format = static_cast<VkFormat>(r.readU32());
            vtxAttrs[i].offset = r.readU32();
        }
    }

    // Depth attachment format (appended field — backward compat)
    uint32_t depthFmt = 0;
    if (r.remaining() >= 4) {
        depthFmt = r.readU32();
    }

    // Blend attachment state (appended field — backward compat)
    bool hasBlendState = false;
    VkPipelineColorBlendAttachmentState blendAtt{};
    blendAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                              VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    if (r.remaining() >= 4) {
        uint32_t hasBlend = r.readU32();
        if (hasBlend && r.remaining() >= 32) {
            hasBlendState = true;
            blendAtt.blendEnable = r.readU32();
            blendAtt.srcColorBlendFactor = static_cast<VkBlendFactor>(r.readU32());
            blendAtt.dstColorBlendFactor = static_cast<VkBlendFactor>(r.readU32());
            blendAtt.colorBlendOp = static_cast<VkBlendOp>(r.readU32());
            blendAtt.srcAlphaBlendFactor = static_cast<VkBlendFactor>(r.readU32());
            blendAtt.dstAlphaBlendFactor = static_cast<VkBlendFactor>(r.readU32());
            blendAtt.alphaBlendOp = static_cast<VkBlendOp>(r.readU32());
            blendAtt.colorWriteMask = r.readU32();
        }
    }

    uint32_t topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    uint32_t primitiveRestartEnable = VK_FALSE;
    uint32_t depthClampEnable = VK_FALSE;
    uint32_t rasterizerDiscardEnable = VK_FALSE;
    uint32_t polygonMode = VK_POLYGON_MODE_FILL;
    uint32_t cullMode = VK_CULL_MODE_NONE;
    uint32_t frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    uint32_t depthBiasEnable = VK_FALSE;
    uint32_t depthTestEnable = VK_FALSE;
    uint32_t depthWriteEnable = VK_FALSE;
    uint32_t depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    uint32_t depthBoundsTestEnable = VK_FALSE;
    uint32_t stencilTestEnable = VK_FALSE;
    VkStencilOpState stencilFront{};
    VkStencilOpState stencilBack{};
    std::vector<VkDynamicState> dynStates;
    if (r.remaining() >= 4) {
        uint32_t hasPipelineState = r.readU32();
        if (hasPipelineState && r.remaining() >= 56) {
            topology = r.readU32();
            primitiveRestartEnable = r.readU32();
            depthClampEnable = r.readU32();
            rasterizerDiscardEnable = r.readU32();
            polygonMode = r.readU32();
            cullMode = r.readU32();
            frontFace = r.readU32();
            depthBiasEnable = r.readU32();
            depthTestEnable = r.readU32();
            depthWriteEnable = r.readU32();
            depthCompareOp = r.readU32();
            depthBoundsTestEnable = r.readU32();
            stencilTestEnable = r.readU32();
            uint32_t dynamicStateCount = r.readU32();
            for (uint32_t i = 0; i < dynamicStateCount && r.remaining() >= 4; i++)
                dynStates.push_back(static_cast<VkDynamicState>(r.readU32()));
            // Stencil front/back ops (appended after dynamic states — 14 u32s)
            if (r.remaining() >= 56) { // 14 * 4 bytes
                stencilFront.failOp = static_cast<VkStencilOp>(r.readU32());
                stencilFront.passOp = static_cast<VkStencilOp>(r.readU32());
                stencilFront.depthFailOp = static_cast<VkStencilOp>(r.readU32());
                stencilFront.compareOp = static_cast<VkCompareOp>(r.readU32());
                stencilFront.compareMask = r.readU32();
                stencilFront.writeMask = r.readU32();
                stencilFront.reference = r.readU32();
                stencilBack.failOp = static_cast<VkStencilOp>(r.readU32());
                stencilBack.passOp = static_cast<VkStencilOp>(r.readU32());
                stencilBack.depthFailOp = static_cast<VkStencilOp>(r.readU32());
                stencilBack.compareOp = static_cast<VkCompareOp>(r.readU32());
                stencilBack.compareMask = r.readU32();
                stencilBack.writeMask = r.readU32();
                stencilBack.reference = r.readU32();
            }
        }
    }
    // Read extra shader stages: TCS/TES/GS (appended — backward compat)
    uint64_t tcsModuleId = 0, tesModuleId = 0, gsModuleId = 0;
    uint32_t patchControlPoints = 0;
    if (r.remaining() >= 4) {
        uint32_t hasExtra = r.readU32();
        if (hasExtra && r.remaining() >= 28) { // 3*8 + 1*4 = 28 bytes
            tcsModuleId = r.readU64();
            tesModuleId = r.readU64();
            gsModuleId = r.readU64();
            patchControlPoints = r.readU32();
            fprintf(stderr, "[Decoder] CreatePipeline extra stages: tcs=%u tes=%u gs=%u patchCP=%u\n",
                    (unsigned)tcsModuleId, (unsigned)tesModuleId,
                    (unsigned)gsModuleId, patchControlPoints);
        }
    }

    std::vector<VkFormat> formats;
    std::vector<VkPipelineColorBlendAttachmentState> blends;
    VkFormat stencilFormat = VK_FORMAT_UNDEFINED;
    bool explicitTargets = dynamicRendering && r.remaining() >= 8;
    if (explicitTargets) {
        uint32_t count = r.readU32();
        stencilFormat = static_cast<VkFormat>(r.readU32());
        if (count > 8 || r.remaining() < count * 36) { error_ = true; return; }
        formats.resize(count);
        blends.resize(count);
        for (uint32_t i = 0; i < count; ++i) {
            formats[i] = static_cast<VkFormat>(r.readU32());
            auto& a = blends[i];
            a.blendEnable = r.readU32();
            a.srcColorBlendFactor = static_cast<VkBlendFactor>(r.readU32());
            a.dstColorBlendFactor = static_cast<VkBlendFactor>(r.readU32());
            a.colorBlendOp = static_cast<VkBlendOp>(r.readU32());
            a.srcAlphaBlendFactor = static_cast<VkBlendFactor>(r.readU32());
            a.dstAlphaBlendFactor = static_cast<VkBlendFactor>(r.readU32());
            a.alphaBlendOp = static_cast<VkBlendOp>(r.readU32());
            a.colorWriteMask = r.readU32();
        }
        if (count != 1) fprintf(stderr, "[Decoder] Pipeline color targets=%u\n", count);
    }

    dynStates.erase(std::remove_if(dynStates.begin(), dynStates.end(),
        [](VkDynamicState state) {
            return state == VK_DYNAMIC_STATE_DEPTH_BOUNDS;
        }), dynStates.end());

    // Do not inject dynamic states the guest never initializes.
    auto dynamic = [&](VkDynamicState state) {
        return dynamicRendering && std::find(dynStates.begin(), dynStates.end(), state) != dynStates.end();
    };

    // Build shader stages — up to 5: VS + TCS + TES + GS + FS
    // (Must be after extra stage IDs are read from stream above)
    VkPipelineShaderStageCreateInfo stages[5]{};
    uint32_t stageCount = 0;
    // Vertex shader (always present)
    stages[stageCount].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[stageCount].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[stageCount].module = vertMod;
    stages[stageCount].pName = "main";
    stageCount++;
    // Tessellation Control Shader (optional)
    VkShaderModule tcsMod = tcsModuleId ? lookup(shaderModules_, tcsModuleId) : VK_NULL_HANDLE;
    if (tcsMod) {
        stages[stageCount].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[stageCount].stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
        stages[stageCount].module = tcsMod;
        stages[stageCount].pName = "main";
        stageCount++;
    }
    // Tessellation Evaluation Shader (optional)
    VkShaderModule tesMod = tesModuleId ? lookup(shaderModules_, tesModuleId) : VK_NULL_HANDLE;
    if (tesMod) {
        stages[stageCount].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[stageCount].stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
        stages[stageCount].module = tesMod;
        stages[stageCount].pName = "main";
        stageCount++;
    }
    // Geometry Shader (optional)
    VkShaderModule gsMod = gsModuleId ? lookup(shaderModules_, gsModuleId) : VK_NULL_HANDLE;
    if (gsMod) {
        stages[stageCount].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[stageCount].stage = VK_SHADER_STAGE_GEOMETRY_BIT;
        stages[stageCount].module = gsMod;
        stages[stageCount].pName = "main";
        stageCount++;
    }
    // Fragment shader (optional)
    if (fragMod) {
        stages[stageCount].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[stageCount].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[stageCount].module = fragMod;
        stages[stageCount].pName = "main";
        stageCount++;
    }

    struct StageConstants {
        std::vector<VkSpecializationMapEntry> entries;
        std::vector<uint8_t> data;
        VkSpecializationInfo info{};
    } constants[5];
    while (explicitTargets && r.remaining()) {
        if (r.remaining() < 8) { error_ = true; return; }
        uint32_t stage = r.readU32(), count = r.readU32();
        uint32_t j = 0;
        while (j < stageCount && stages[j].stage != stage) ++j;
        if (j == stageCount || count > r.remaining() / 8) { error_ = true; return; }
        auto& c = constants[j];
        for (uint32_t k = 0; k < count; ++k) {
            if (r.remaining() < 8) { error_ = true; return; }
            uint32_t id = r.readU32(), len = r.readU32();
            if (!len || ((uint64_t(len) + 3) & ~3ull) > r.remaining()) { error_ = true; return; }
            size_t off = c.data.size();
            c.entries.push_back({id, uint32_t(off), len});
            c.data.resize(off + len);
            r.readBytes(c.data.data() + off, len);
        }
        c.info = {uint32_t(c.entries.size()), c.entries.data(), c.data.size(), c.data.data()};
        stages[j].pSpecializationInfo = &c.info;
    }

    fprintf(stderr, "[Decoder] CreatePipeline vtxInput: %zu bindings, %zu attrs depthFmt=%u blend=%d (en=%u src=%u dst=%u op=%u mask=0x%x) topo=%u cull=%u front=%u dt=%u dw=%u ste=%u rastDiscard=%u dyn=%zu dynVals=[",
            vtxBindings.size(), vtxAttrs.size(), depthFmt, (int)hasBlendState,
            blendAtt.blendEnable, blendAtt.srcColorBlendFactor, blendAtt.dstColorBlendFactor,
            blendAtt.colorBlendOp, blendAtt.colorWriteMask, topology, cullMode, frontFace,
            depthTestEnable, depthWriteEnable, stencilTestEnable, rasterizerDiscardEnable, dynStates.size());
    for (size_t i = 0; i < dynStates.size(); i++)
        fprintf(stderr, "%s%u", i?",":"", (unsigned)dynStates[i]);
    fprintf(stderr, "]\n");
    for (size_t i = 0; i < vtxBindings.size(); i++)
        fprintf(stderr, "  binding[%zu]: slot=%u stride=%u rate=%u\n", i,
                vtxBindings[i].binding, vtxBindings[i].stride, vtxBindings[i].inputRate);
    for (size_t i = 0; i < vtxAttrs.size(); i++)
        fprintf(stderr, "  attr[%zu]: loc=%u bind=%u fmt=%u off=%u\n", i,
                vtxAttrs[i].location, vtxAttrs[i].binding, vtxAttrs[i].format, vtxAttrs[i].offset);

    VkPipelineVertexInputStateCreateInfo vertexInput{};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInput.vertexBindingDescriptionCount = (uint32_t)vtxBindings.size();
    vertexInput.pVertexBindingDescriptions = vtxBindings.data();
    vertexInput.vertexAttributeDescriptionCount = (uint32_t)vtxAttrs.size();
    vertexInput.pVertexAttributeDescriptions = vtxAttrs.data();

    VkPipelineInputAssemblyStateCreateInfo inputAsm{};
    inputAsm.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAsm.topology = static_cast<VkPrimitiveTopology>(topology);
    inputAsm.primitiveRestartEnable = primitiveRestartEnable;

    // Tessellation state (only when TCS+TES are present)
    bool hasTessellation = (tcsMod && tesMod);
    VkPipelineTessellationStateCreateInfo tessState{};
    tessState.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
    tessState.patchControlPoints = patchControlPoints ? patchControlPoints : 3; // default 3 (triangles)

    // Use dynamic viewport/scissor — DXVK sends garbage viewport values
    // because it uses VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT.
    // We'll set the actual viewport in BeginRendering from the swapchain extent.
    VkViewport viewport{0, 0, (float)realW, (float)realH, 0, 1};
    VkRect2D scissor{{0,0}, {realW, realH}};

    VkPipelineViewportStateCreateInfo vpState{};
    vpState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vpState.viewportCount = dynamic(VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT) ? 0 : 1;
    vpState.scissorCount = dynamic(VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT) ? 0 : 1;

    // Dynamic state: only for dynamic rendering (DXVK path).
    // Legacy render pass (guest_sim) uses static viewport/scissor.
    VkPipelineDynamicStateCreateInfo dynState{};
    dynState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynState.dynamicStateCount = (uint32_t)dynStates.size();
    dynState.pDynamicStates = dynStates.data();

    if (dynamicRendering) {
        if (vpState.viewportCount && !dynamic(VK_DYNAMIC_STATE_VIEWPORT)) vpState.pViewports = &viewport;
        if (vpState.scissorCount && !dynamic(VK_DYNAMIC_STATE_SCISSOR)) vpState.pScissors = &scissor;
    } else {
        // Static viewport for legacy render pass
        vpState.pViewports = &viewport;
        vpState.pScissors = &scissor;
        dynState.dynamicStateCount = 0; // no dynamic state
    }

    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.lineWidth = 1.0f;
    raster.cullMode = VK_CULL_MODE_NONE; // don't cull — DXVK manages culling
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.depthClampEnable = depthClampEnable;
    raster.rasterizerDiscardEnable = rasterizerDiscardEnable;
    raster.polygonMode = static_cast<VkPolygonMode>(polygonMode);
    raster.cullMode = static_cast<VkCullModeFlags>(cullMode);
    raster.frontFace = static_cast<VkFrontFace>(frontFace);
    raster.depthBiasEnable = depthBiasEnable;

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &blendAtt;

    // Depth/stencil state (all values set via dynamic state)
    VkPipelineDepthStencilStateCreateInfo depthStencil{};
    depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depthStencil.depthTestEnable = depthTestEnable;
    depthStencil.depthWriteEnable = depthWriteEnable;
    depthStencil.depthCompareOp = static_cast<VkCompareOp>(depthCompareOp);
    depthStencil.depthBoundsTestEnable = depthBoundsTestEnable;
    depthStencil.stencilTestEnable = stencilTestEnable;
    depthStencil.front = stencilFront;
    depthStencil.back = stencilBack;

    // Dynamic rendering info (Vulkan 1.3)
    VkPipelineRenderingCreateInfo renderingInfo{};
    VkFormat colorFormat = static_cast<VkFormat>(colorFmt);
    VkFormat depthFormat = static_cast<VkFormat>(depthFmt);
    HostSwapchain* scFmt = getFirstSwapchain();
    // Only override colorFormat for blit/present pipelines (0 vertex bindings, single attachment)
    bool isLdrFormat = (colorFmt < 97);
    if (scFmt && dynamicRendering && vtxBindings.empty() && isLdrFormat) {
        colorFormat = scFmt->format;
    }

    VkGraphicsPipelineCreateInfo pInfo{};
    pInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pInfo.stageCount = stageCount;
    pInfo.pStages = stages;
    pInfo.pVertexInputState = &vertexInput;
    pInfo.pInputAssemblyState = &inputAsm;
    pInfo.pTessellationState = hasTessellation ? &tessState : nullptr;
    pInfo.pViewportState = &vpState;
    pInfo.pRasterizationState = &raster;
    pInfo.pMultisampleState = &ms;
    pInfo.pColorBlendState = &cb;
    pInfo.pDepthStencilState = &depthStencil;
    pInfo.pDynamicState = dynState.dynamicStateCount > 0 ? &dynState : nullptr;
    pInfo.layout = lookup(pipelineLayouts_, layoutId);

    if (dynamicRendering) {
        renderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        renderingInfo.colorAttachmentCount = 1;
        renderingInfo.pColorAttachmentFormats = &colorFormat;
        if (depthFmt) {
            renderingInfo.depthAttachmentFormat = depthFormat;
            // For combined depth-stencil formats, also set stencilAttachmentFormat
            if (depthFormat == VK_FORMAT_D24_UNORM_S8_UINT ||
                depthFormat == VK_FORMAT_D32_SFLOAT_S8_UINT ||
                depthFormat == VK_FORMAT_D16_UNORM_S8_UINT)
                renderingInfo.stencilAttachmentFormat = depthFormat;
        }
        if (explicitTargets) {
            cb.attachmentCount = renderingInfo.colorAttachmentCount = uint32_t(formats.size());
            cb.pAttachments = blends.data();
            renderingInfo.pColorAttachmentFormats = formats.data();
            renderingInfo.stencilAttachmentFormat = stencilFormat;
        }
        pInfo.pNext = &renderingInfo;
        pInfo.renderPass = VK_NULL_HANDLE;
    } else {
        pInfo.renderPass = lookup(renderPasses_, renderPassId);
        pInfo.subpass = 0;
    }

    fprintf(stderr, "[Decoder] CreatePipeline PRE: layout=%p stages=%u tess=%d gs=%d dynState=%p raster=%p\n",
            (void*)pInfo.layout, stageCount, (int)hasTessellation, (gsMod!=VK_NULL_HANDLE),
            (void*)pInfo.pDynamicState, (void*)pInfo.pRasterizationState);
    VkPipeline pipeline;
    auto _pipeT0 = rtNowUs();
    VkResult vr = vkCreateGraphicsPipelines(device_, pipelineCache_, 1, &pInfo, nullptr, &pipeline);
    fprintf(stderr, "[Decoder] CreatePipeline result=%d time=%.2fms\n", (int)vr, (rtNowUs()-_pipeT0)/1000.0);
    if (vr != VK_SUCCESS) {
        store(pipelines_, pipelineId, (VkPipeline)VK_NULL_HANDLE);
        return;
    }
    store(pipelines_, pipelineId, pipeline);
}

void VnDecoder::handleCreateComputePipeline(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t pipelineId = r.readU64();
    uint64_t layoutId = r.readU64();
    uint64_t shaderModuleId = r.readU64();

    VkShaderModule shaderMod = lookup(shaderModules_, shaderModuleId);
    VkPipelineLayout layout = lookup(pipelineLayouts_, layoutId);

    fprintf(stderr, "[Decoder] CreateComputePipeline: id=%llu layout=%llu shader=%llu -> mod=%p layout=%p\n",
            (unsigned long long)pipelineId, (unsigned long long)layoutId,
            (unsigned long long)shaderModuleId, (void*)shaderMod, (void*)layout);

    if (!shaderMod || !layout) {
        fprintf(stderr, "[Decoder] CreateComputePipeline: missing shader or layout, skipping\n");
        store(pipelines_, pipelineId, (VkPipeline)VK_NULL_HANDLE);
        return;
    }

    VkPipelineShaderStageCreateInfo stageInfo{};
    stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stageInfo.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stageInfo.module = shaderMod;
    stageInfo.pName = "main";

    VkComputePipelineCreateInfo pInfo{};
    pInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pInfo.stage = stageInfo;
    pInfo.layout = layout;

    VkPipeline pipeline;
    VkResult vr = vkCreateComputePipelines(device_, pipelineCache_, 1, &pInfo, nullptr, &pipeline);
    fprintf(stderr, "[Decoder] CreateComputePipeline result=%d\n", (int)vr);
    if (vr != VK_SUCCESS) {
        store(pipelines_, pipelineId, (VkPipeline)VK_NULL_HANDLE);
        return;
    }
    store(pipelines_, pipelineId, pipeline);
}

void VnDecoder::handleCreateFramebuffer(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t fbId = r.readU64();
    uint64_t rpId = r.readU64();
    uint64_t ivId = r.readU64();
    uint32_t w = r.readU32();
    uint32_t h = r.readU32();

    VkImageView iv = lookup(imageViews_, ivId);

    VkFramebufferCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    info.renderPass = lookup(renderPasses_, rpId);
    info.attachmentCount = 1;
    info.pAttachments = &iv;
    info.width = w;
    info.height = h;
    info.layers = 1;

    VkFramebuffer fb;
    if (vkCreateFramebuffer(device_, &info, nullptr, &fb) != VK_SUCCESS) {
        error_ = true;
        return;
    }
    store(framebuffers_, fbId, fb);
}

void VnDecoder::handleCreateCommandPool(VnStreamReader& r) {
    VnDecode_vkCreateCommandPool a;
    vn_decode_vkCreateCommandPool(&r, &a);
    fprintf(stderr, "[Decoder] CreateCmdPool: id=%llu flags=%u family=%u\n",
            (unsigned long long)a.pCommandPool, a.pCreateInfo_flags, a.pCreateInfo_queueFamilyIndex);

    VkCommandPoolCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    info.flags = a.pCreateInfo_flags | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    info.queueFamilyIndex = a.pCreateInfo_queueFamilyIndex;

    VkCommandPool pool;
    VkResult vr = vkCreateCommandPool(device_, &info, nullptr, &pool);
    fprintf(stderr, "[Decoder] CreateCmdPool result=%d pool=%p\n", (int)vr, (void*)pool);
    fflush(stderr);
    if (vr != VK_SUCCESS) {
        fprintf(stderr, "[Decoder] CreateCmdPool FAILED\n");
        error_ = true;
        return;
    }
    store(commandPools_, a.pCommandPool, pool);
}

void VnDecoder::handleAllocateCommandBuffers(VnStreamReader& r) {
    // Debug: print raw bytes at current position
    const uint8_t* p = r.currentPtr();
    fprintf(stderr, "[Decoder] AllocCmdBuf raw: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
            p[0],p[1],p[2],p[3], p[4],p[5],p[6],p[7],
            p[8],p[9],p[10],p[11], p[12],p[13],p[14],p[15],
            p[16],p[17],p[18],p[19], p[20],p[21],p[22],p[23]);

    uint64_t deviceId = r.readU64();
    uint64_t poolId = r.readU64();
    uint64_t cbId = r.readU64();

    VkCommandPool pool = lookup(commandPools_, poolId);
    fprintf(stderr, "[Decoder] AllocCmdBuf: dev=%llu pool=%llu->%p cb=%llu\n",
            (unsigned long long)deviceId, (unsigned long long)poolId, (void*)pool, (unsigned long long)cbId);
    if (!pool) { error_ = true; return; }

    VkCommandBufferAllocateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    info.commandPool = pool;
    info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    info.commandBufferCount = 1;

    VkCommandBuffer cb;
    VkResult vr = vkAllocateCommandBuffers(device_, &info, &cb);
    fprintf(stderr, "[Decoder] AllocCmdBuf result=%d cb=%p\n", (int)vr, (void*)cb);
    fflush(stderr);
    if (vr != VK_SUCCESS) {
        fprintf(stderr, "[Decoder] AllocCmdBuf FAILED\n");
        error_ = true;
        return;
    }
    store(commandBuffers_, cbId, cb);
}

// --- Command buffer recording ---

void VnDecoder::handleBeginCommandBuffer(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    cbDownloads.erase(cbId);
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
#ifdef VBOXGPU_VERBOSE
    fprintf(stderr, "[Decoder] BeginCmdBuf: cbId=0x%llx -> cb=%p (map size=%zu)\n",
            (unsigned long long)cbId, (void*)cb, commandBuffers_.size());
    fflush(stderr);
#endif
    if (!cb) { error_ = true; return; }

    // Ensure CB is idle before resetting.
    // For CBs in batched submits, cbLastFence_ may be null; fall back to lastBatchFence_.
    {
        VkFence waitFence = VK_NULL_HANDLE;
        auto it = cbLastFence_.find(cbId);
        if (it != cbLastFence_.end() && it->second != VK_NULL_HANDLE)
            waitFence = it->second;
        else if (lastBatchFence_ != VK_NULL_HANDLE)
            waitFence = lastBatchFence_;

        if (waitFence != VK_NULL_HANDLE) {
            // Use 5-second timeout to avoid hanging forever on device lost.
            VkResult wr = vkWaitForFences(device_, 1, &waitFence, VK_TRUE, 5000000000ULL);
            if (wr != VK_SUCCESS) {
                fprintf(stderr, "[Decoder] BeginCB FENCE WAIT FAILED: cbId=0x%llx result=%d\n",
                        (unsigned long long)cbId, (int)wr);
                recordVkError(wr, "BeginCB fence wait");
                error_ = true; return;
            }
        }
    }
    // Clear per-CB rendering state — CB reset invalidates any active render pass.
    // Without this, a stale cbIsSwapchain_ entry lets EndRendering call
    // vkCmdEndRendering on a reset CB, crashing NVIDIA drivers.
    cbIsSwapchain_.erase(cbId);
    // Erase per-CB fence entry so cbLastFence_ doesn't accumulate stale entries for
    // freed command buffers. The entry will be re-created on next QueueSubmit.
    cbLastFence_.erase(cbId);

    if (vkResetCommandBuffer(cb, 0) != VK_SUCCESS) { error_ = true; return; }
    auto arena = uploads_.find(cbId);
    if (arena != uploads_.end()) {
        for (auto& buf : arena->second.retired) freeUpload(buf);
        arena->second.retired.clear();
        arena->second.used = 0;
    }
    VkCommandBufferBeginInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    VkResult beginRes = vkBeginCommandBuffer(cb, &info);
    if (beginRes != VK_SUCCESS) { error_ = true; return; }

    // Global memory barrier at start of every CB recording.
    // Compensates for stripped wait semaphores: ensures all GPU writes from
    // prior queue submissions on the same queue are visible when this CB runs.
    // Required for multi-CB pipelines (e.g., 3D render CB → blit CB) where
    // the cross-CB synchronization semaphores were stripped by the host decoder.
    VkMemoryBarrier memBarrier{};
    memBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    memBarrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    memBarrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    vkCmdPipelineBarrier(cb,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        0, 1, &memBarrier, 0, nullptr, 0, nullptr);
}

void VnDecoder::handleEndCommandBuffer(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkResult vr = vkEndCommandBuffer(cb);
    if (vr != VK_SUCCESS) { error_ = true; }
}

void VnDecoder::handleCmdBeginRenderPass(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t rpId = r.readU64();
    uint64_t fbId = r.readU64();
    uint32_t w = r.readU32();
    uint32_t h = r.readU32();
    float cr = r.readF32(), cg = r.readF32(), cb_ = r.readF32(), ca = r.readF32();

    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkRenderPass rp = lookup(renderPasses_, rpId);
    VkFramebuffer fb = lookup(framebuffers_, fbId);
    if (!cb || !rp || !fb) {
        fprintf(stderr, "[Decoder] BeginRenderPass SKIP: cb=%p rp=%p fb=%p (ids: cb=%u rp=%u fb=%u)\n",
                (void*)cb, (void*)rp, (void*)fb,
                (unsigned)cbId, (unsigned)rpId, (unsigned)fbId);
        return;
    }

    VkClearValue clearVal = {{{cr, cg, cb_, ca}}};
    VkRenderPassBeginInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    info.renderPass = rp;
    info.framebuffer = fb;
    info.renderArea = {{0,0}, {w, h}};
    info.clearValueCount = 1;
    info.pClearValues = &clearVal;

    vkCmdBeginRenderPass(cb, &info, VK_SUBPASS_CONTENTS_INLINE);
    cbIsSwapchain_[cbId] = false;
}

void VnDecoder::handleCmdEndRenderPass(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (!cb || !cbIsSwapchain_.erase(cbId)) return;
    vkCmdEndRenderPass(cb);
}

void VnDecoder::handleCmdBeginRendering(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t areaX = r.readU32();
    uint32_t areaY = r.readU32();
    uint32_t areaW = r.readU32();
    uint32_t areaH = r.readU32();
    uint32_t loadOp = r.readU32();
    uint32_t storeOp = r.readU32();
    float cr = r.readF32(), cg = r.readF32(), cb_ = r.readF32(), ca = r.readF32();
    uint64_t imageViewId = r.readU64(); // 0 = swapchain, nonzero = specific view
    traceAccess("color-target",imageViewId);

    // Depth attachment (appended field — check remaining for backward compat)
    uint32_t hasDepth = 0;
    uint64_t depthViewId = 0;
    uint32_t depthLoadOp = 0, depthStoreOp = 0;
    float clearDepth = 1.0f;
    if (r.remaining() >= 4) {
        hasDepth = r.readU32();
        if (hasDepth && r.remaining() >= 20) { // u64 + u32 + u32 + f32 = 20 bytes
            depthViewId = r.readU64();
            depthLoadOp = r.readU32();
            depthStoreOp = r.readU32();
            clearDepth = r.readF32();
        }
    }

    // Stencil attachment (appended after depth — check remaining for backward compat)
    uint32_t hasStencil = 0;
    uint64_t stencilViewId = 0;
    uint32_t stencilLoadOp = 0, stencilStoreOp = 0;
    uint32_t clearStencil = 0;
    if (r.remaining() >= 4) {
        hasStencil = r.readU32();
        if (hasStencil && r.remaining() >= 20) { // u64 + u32 + u32 + u32 = 20 bytes
            stencilViewId = r.readU64();
            stencilLoadOp = r.readU32();
            stencilStoreOp = r.readU32();
            clearStencil = r.readU32();
        }
    }

    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (!cb) return;

    HostSwapchain* sc = nullptr;
    for (auto& [id, s] : swapchains_) { sc = &s; break; }

    VkImageView targetView = VK_NULL_HANDLE;
    VkImage targetImage = VK_NULL_HANDLE;
    bool isSwapchain = false;

    // An explicit swapchain image view may be sRGB even if the image is UNORM.
    bool tagged = (imageViewId >> 63) != 0;
    if (imageViewId) targetView = lookup(imageViews_, imageViewId & ~(1ull << 63));
    if (tagged && scopedSwapImages) {
        auto imageId = lookup(swapViewImages, imageViewId & ~(1ull << 63));
        sc = getSwapchain(imageId >> 32);
        targetImage = lookup(images_, imageId);
        if (!targetView || !targetImage || !sc) { error_ = true; return; }
        isSwapchain = true;
    } else if ((!imageViewId || tagged) && sc && !sc->imageViews.empty()) {
        if (!targetView) targetView = sc->imageViews[sc->currentImageIndex];
        targetImage = sc->images[sc->currentImageIndex];
        isSwapchain = true;
    }

    if (!targetView) {
        return;
    }
    dbgIs1080p_ = (areaW > 1280 || areaH > 720);
    cbIsSwapchain_[cbId] = isSwapchain;

    VkRenderingAttachmentInfo colorAttachment{};
    colorAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    colorAttachment.imageView = targetView;
    colorAttachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    colorAttachment.loadOp = static_cast<VkAttachmentLoadOp>(loadOp);
    colorAttachment.storeOp = static_cast<VkAttachmentStoreOp>(storeOp);
    colorAttachment.clearValue.color = {{cr, cg, cb_, ca}};

    // Clamp render area only for swapchain passes (internal RTs keep their full size)
    uint32_t clampedW = areaW, clampedH = areaH;
    if (isSwapchain && sc) {
        clampedW = std::min(areaW, sc->extent.width);
        clampedH = std::min(areaH, sc->extent.height);
    }

    // Depth attachment info
    VkRenderingAttachmentInfo depthAttachment{};
    VkImageView depthView = VK_NULL_HANDLE;
    if (hasDepth) {
        depthView = lookup(imageViews_, depthViewId);
        if (depthView) {
            depthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            depthAttachment.imageView = depthView;
            depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            depthAttachment.loadOp = static_cast<VkAttachmentLoadOp>(depthLoadOp);
            depthAttachment.storeOp = static_cast<VkAttachmentStoreOp>(depthStoreOp);
            depthAttachment.clearValue.depthStencil = {clearDepth, clearStencil};
        }
    }

    // Stencil attachment info
    VkRenderingAttachmentInfo stencilAttachment{};
    VkImageView stencilView = VK_NULL_HANDLE;
    if (hasStencil) {
        stencilView = lookup(imageViews_, stencilViewId);
        if (stencilView) {
            stencilAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            stencilAttachment.imageView = stencilView;
            stencilAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            stencilAttachment.loadOp = static_cast<VkAttachmentLoadOp>(stencilLoadOp);
            stencilAttachment.storeOp = static_cast<VkAttachmentStoreOp>(stencilStoreOp);
            stencilAttachment.clearValue.depthStencil = {clearDepth, clearStencil};
        }
    }

    VkRenderingInfo renderingInfo{};
    renderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    renderingInfo.renderArea = {{(int32_t)areaX, (int32_t)areaY}, {clampedW, clampedH}};
    renderingInfo.layerCount = 1;
    renderingInfo.colorAttachmentCount = 1;
    renderingInfo.pColorAttachments = &colorAttachment;
    if (hasDepth && depthView)
        renderingInfo.pDepthAttachment = &depthAttachment;
    if (hasStencil && stencilView)
        renderingInfo.pStencilAttachment = &stencilAttachment;

    // Transition image to COLOR_ATTACHMENT_OPTIMAL (only for swapchain — non-swapchain images
    // are transitioned by the rendering commands themselves)
    if (isSwapchain && targetImage) {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = targetImage;
        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        vkCmdPipelineBarrier(cb,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    vkCmdBeginRendering(cb, &renderingInfo);

    // Removed — DXVK sets viewport/scissor via dynamic state commands
}

// Separate function for SEH: MSVC forbids __try in functions with C++ object unwinding.
static void safeEndRendering(VkCommandBuffer cb, uint64_t cbId) {
    __try {
        vkCmdEndRendering(cb);
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        fprintf(stderr, "[Decoder] EndRendering: NVIDIA driver exception caught (cb=%p cbId=0x%llx), skipping\n",
                (void*)cb, (unsigned long long)cbId);
    }
}

void VnDecoder::handleCmdEndRendering(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (!cb) return;

    // Use per-CB tracking to determine if this CB was in a swapchain render pass.
    // The global activeRenderingIsSwapchain_ flag is unreliable when multiple CBs
    // are recorded concurrently and interleave their BeginRendering calls.
    auto it = cbIsSwapchain_.find(cbId);
    if (it == cbIsSwapchain_.end()) {
        // CB not in a rendering pass — guard against double-EndRendering. Calling
        // vkCmdEndRendering outside a render pass causes NVIDIA driver null-deref crash.
        fprintf(stderr, "[Decoder] EndRendering SKIP: cbId=0x%llx not in rendering state\n",
                (unsigned long long)cbId);
        fflush(stderr);
        return;
    }
    cbIsSwapchain_.erase(it);
    safeEndRendering(cb, cbId);
    // DXVK sends its own vkCmdPipelineBarrier2 in the command stream to transition
    // the swapchain image COLOR_ATTACHMENT_OPTIMAL → PRESENT_SRC_KHR before QueuePresent.
    // Do NOT insert an extra barrier here — it causes double-transition → device lost.
}

void VnDecoder::handleCmdBeginRenderingMRT(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t areaX = r.readU32(), areaY = r.readU32();
    uint32_t areaW = r.readU32(), areaH = r.readU32();
    uint32_t colorCount = r.readU32();
    if (colorCount > 8) { error_ = true; return; }

    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (!cb) return;

    HostSwapchain* sc = nullptr;
    for (auto& [id, s] : swapchains_) { sc = &s; break; }

    // Build color attachment array
    std::vector<VkRenderingAttachmentInfo> colorAtts(colorCount);
    bool isSwapchain = false;
    VkImage swapImg = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < colorCount; i++) {
        uint64_t viewId = r.readU64();
        traceAccess("color-target",viewId);
        uint32_t loadOp = r.readU32(), storeOp = r.readU32();
        float cr = r.readF32(), cg = r.readF32(), ccb = r.readF32(), ca = r.readF32();

        VkImageView view = VK_NULL_HANDLE;
        if (viewId != UINT64_MAX) {
            if (viewId) view = lookup(imageViews_, viewId & ~(1ull << 63));
            if ((viewId >> 63) && scopedSwapImages) {
                auto imageId = lookup(swapViewImages, viewId & ~(1ull << 63));
                sc = getSwapchain(imageId >> 32);
                swapImg = lookup(images_, imageId);
                if (!view || !swapImg || !sc) { error_ = true; return; }
                isSwapchain = true;
            } else if ((!viewId || (viewId >> 63)) && sc && !sc->imageViews.empty()) {
                if (!view) view = sc->imageViews[sc->currentImageIndex];
                swapImg = sc->images[sc->currentImageIndex];
                isSwapchain = true;
            }
        }

        colorAtts[i] = {};
        colorAtts[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colorAtts[i].imageView = view;
        colorAtts[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorAtts[i].loadOp = static_cast<VkAttachmentLoadOp>(loadOp);
        colorAtts[i].storeOp = static_cast<VkAttachmentStoreOp>(storeOp);
        colorAtts[i].clearValue.color = {{cr, cg, ccb, ca}};
    }

    // Remove attachments with NULL imageView (keep count correct but use VK_NULL_HANDLE)
    // Vulkan allows NULL imageView for unused MRT slots

    // Depth
    uint32_t hasDepth = r.readU32();
    VkRenderingAttachmentInfo depthAtt{};
    VkImageView depthView = VK_NULL_HANDLE;
    if (hasDepth) {
        depthView = lookup(imageViews_, r.readU64());
        if (depthView) {
            depthAtt.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            depthAtt.imageView = depthView;
            depthAtt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            depthAtt.loadOp = static_cast<VkAttachmentLoadOp>(r.readU32());
            depthAtt.storeOp = static_cast<VkAttachmentStoreOp>(r.readU32());
            depthAtt.clearValue.depthStencil.depth = r.readF32();
        } else { r.readU32(); r.readU32(); r.readF32(); } // skip fields
    }

    // Stencil
    uint32_t hasStencil = r.readU32();
    VkRenderingAttachmentInfo stencilAtt{};
    VkImageView stencilView = VK_NULL_HANDLE;
    if (hasStencil) {
        stencilView = lookup(imageViews_, r.readU64());
        if (stencilView) {
            stencilAtt.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            stencilAtt.imageView = stencilView;
            stencilAtt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            stencilAtt.loadOp = static_cast<VkAttachmentLoadOp>(r.readU32());
            stencilAtt.storeOp = static_cast<VkAttachmentStoreOp>(r.readU32());
            stencilAtt.clearValue.depthStencil.stencil = r.readU32();
        } else { r.readU32(); r.readU32(); r.readU32(); }
    }

    cbIsSwapchain_[cbId] = isSwapchain;

    uint32_t clampedW = areaW, clampedH = areaH;
    if (isSwapchain && sc) {
        clampedW = std::min(areaW, sc->extent.width);
        clampedH = std::min(areaH, sc->extent.height);
    }

    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = {{(int32_t)areaX, (int32_t)areaY}, {clampedW, clampedH}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = (uint32_t)colorAtts.size();
    ri.pColorAttachments = colorAtts.data();
    if (hasDepth && depthView) ri.pDepthAttachment = &depthAtt;
    if (hasStencil && stencilView) ri.pStencilAttachment = &stencilAtt;

    if (isSwapchain && swapImg) {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = swapImg;
        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    static int mrtLog = 0;
    if (mrtLog++ < 5)
        fprintf(stderr, "[Decoder] MRT BeginRendering: %u color attachments\n", colorCount);

    vkCmdBeginRendering(cb, &ri);
}

void VnDecoder::handleCmdBindPipeline(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t bindPoint = r.readU32();
    uint64_t pipId = r.readU64();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkPipeline pip = lookup(pipelines_, pipId);
    if (!cb || !pip) {
        fprintf(stderr, "[Decoder] BindPipeline SKIP: cb=%p pip=%p (cbId=%llu pipId=%llu)\n",
                (void*)cb, (void*)pip, (unsigned long long)cbId, (unsigned long long)pipId);
        return;
    }
    vkCmdBindPipeline(cb, static_cast<VkPipelineBindPoint>(bindPoint), pip);
    // Dynamic state (viewport, scissor, cull mode, etc.) persists across pipeline
    // binds in Vulkan — do NOT override here; DXVK manages these via Set* commands.
}

void VnDecoder::handleCmdSetViewport(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    VkViewport vp;
    vp.x = r.readF32(); vp.y = r.readF32();
    vp.width = r.readF32(); vp.height = r.readF32();
    vp.minDepth = r.readF32(); vp.maxDepth = r.readF32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (!cb) return;
    // Use WithCount — pipeline declares VIEWPORT_WITH_COUNT for dynamic rendering
    static PFN_vkCmdSetViewportWithCount pfn = nullptr;
    if (!pfn) pfn = (PFN_vkCmdSetViewportWithCount)vkGetDeviceProcAddr(device_, "vkCmdSetViewportWithCount");
    if (pfn) pfn(cb, 1, &vp);
    else vkCmdSetViewport(cb, 0, 1, &vp);
}

void VnDecoder::handleCmdSetScissor(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    VkRect2D sc;
    sc.offset.x = r.readI32(); sc.offset.y = r.readI32();
    sc.extent.width = r.readU32(); sc.extent.height = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (!cb) return;
    // Use WithCount — pipeline declares SCISSOR_WITH_COUNT for dynamic rendering
    static PFN_vkCmdSetScissorWithCount pfn = nullptr;
    if (!pfn) pfn = (PFN_vkCmdSetScissorWithCount)vkGetDeviceProcAddr(device_, "vkCmdSetScissorWithCount");
    if (pfn) pfn(cb, 1, &sc);
    else vkCmdSetScissor(cb, 0, 1, &sc);
}

void VnDecoder::handleCmdSetCullMode(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t cullMode = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetCullMode(cb, static_cast<VkCullModeFlags>(cullMode));
}

void VnDecoder::handleCmdSetFrontFace(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t frontFace = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetFrontFace(cb, static_cast<VkFrontFace>(frontFace));
}

void VnDecoder::handleCmdSetPrimitiveTopology(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t topology = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetPrimitiveTopology(cb, static_cast<VkPrimitiveTopology>(topology));
}

void VnDecoder::handleCmdSetDepthTestEnable(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t enable = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetDepthTestEnable(cb, enable);
}

void VnDecoder::handleCmdSetDepthWriteEnable(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t enable = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetDepthWriteEnable(cb, enable);
}

void VnDecoder::handleCmdSetDepthCompareOp(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t compareOp = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetDepthCompareOp(cb, static_cast<VkCompareOp>(compareOp));
}

void VnDecoder::handleCmdSetDepthBoundsTestEnable(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t enable = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetDepthBoundsTestEnable(cb, enable);
}

void VnDecoder::handleCmdSetDepthBiasEnable(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t enable = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetDepthBiasEnable(cb, enable);
}

void VnDecoder::handleCmdSetStencilTestEnable(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t enable = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetStencilTestEnable(cb, enable);
}

void VnDecoder::handleCmdSetStencilOp(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t faceMask = r.readU32();
    uint32_t failOp = r.readU32();
    uint32_t passOp = r.readU32();
    uint32_t depthFailOp = r.readU32();
    uint32_t compareOp = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetStencilOp(cb, static_cast<VkStencilFaceFlags>(faceMask),
        static_cast<VkStencilOp>(failOp), static_cast<VkStencilOp>(passOp),
        static_cast<VkStencilOp>(depthFailOp), static_cast<VkCompareOp>(compareOp));
}

void VnDecoder::handleCmdSetStencilCompareMask(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t faceMask = r.readU32();
    uint32_t compareMask = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetStencilCompareMask(cb, static_cast<VkStencilFaceFlags>(faceMask), compareMask);
}

void VnDecoder::handleCmdSetStencilWriteMask(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t faceMask = r.readU32();
    uint32_t writeMask = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetStencilWriteMask(cb, static_cast<VkStencilFaceFlags>(faceMask), writeMask);
}

void VnDecoder::handleCmdSetStencilReference(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t faceMask = r.readU32();
    uint32_t reference = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetStencilReference(cb, static_cast<VkStencilFaceFlags>(faceMask), reference);
}

void VnDecoder::handleCmdBindVertexBuffers(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t firstBinding = r.readU32(), bindingCount = r.readU32();
    std::vector<VkBuffer> buffers(bindingCount);
    std::vector<VkDeviceSize> offsets(bindingCount), sizes(bindingCount), strides(bindingCount);
    bool hasStrides = false;
    for (uint32_t i = 0; i < bindingCount; i++) {
        uint64_t bufId = r.readU64();
        buffers[i] = lookup(buffers_, bufId);
        offsets[i] = r.readU64();
        sizes[i] = r.readU64();
        strides[i] = r.readU64();
        if (strides[i] != 0) hasStrides = true;
    }
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (!cb) return;
    if (hasStrides) {
        vkCmdBindVertexBuffers2(cb, firstBinding, bindingCount,
            buffers.data(), offsets.data(), sizes.data(), strides.data());
    } else {
        vkCmdBindVertexBuffers(cb, firstBinding, bindingCount, buffers.data(), offsets.data());
    }
}

void VnDecoder::handleCmdBindIndexBuffer(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t bufId = r.readU64();
    uint64_t offset = r.readU64();
    uint32_t indexType = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkBuffer buf = lookup(buffers_, bufId);
    if (!cb || !buf) return;
    vkCmdBindIndexBuffer(cb, buf, offset, static_cast<VkIndexType>(indexType));
}

void VnDecoder::handleCmdDrawIndexed(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t indexCount = r.readU32(), instanceCount = r.readU32();
    uint32_t firstIndex = r.readU32();
    int32_t vertexOffset = r.readI32();
    uint32_t firstInstance = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (!cb || !cbIsSwapchain_.count(cbId)) return;
    vkCmdDrawIndexed(cb, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}

void VnDecoder::handleCmdDrawIndirect(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t bufId = r.readU64();
    uint64_t offset = r.readU64();
    uint32_t drawCount = r.readU32();
    uint32_t stride = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkBuffer buf = lookup(buffers_, bufId);
    if (!cb || !buf || !cbIsSwapchain_.count(cbId)) return;
    vkCmdDrawIndirect(cb, buf, offset, drawCount, stride);
}

void VnDecoder::handleCmdDrawIndexedIndirect(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t bufId = r.readU64();
    uint64_t offset = r.readU64();
    uint32_t drawCount = r.readU32();
    uint32_t stride = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkBuffer buf = lookup(buffers_, bufId);
    if (!cb || !buf || !cbIsSwapchain_.count(cbId)) return;
    vkCmdDrawIndexedIndirect(cb, buf, offset, drawCount, stride);
}

void VnDecoder::handleCmdSetRasterizerDiscardEnable(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t enable = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetRasterizerDiscardEnable(cb, enable);
}

void VnDecoder::handleCmdSetPrimitiveRestartEnable(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t enable = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetPrimitiveRestartEnable(cb, enable);
}

void VnDecoder::handleCmdSetBlendConstants(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    float bc[4];
    bc[0] = r.readF32(); bc[1] = r.readF32();
    bc[2] = r.readF32(); bc[3] = r.readF32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetBlendConstants(cb, bc);
}

void VnDecoder::handleCmdSetDepthBias(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    float constantFactor = r.readF32();
    float clamp = r.readF32();
    float slopeFactor = r.readF32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (cb) vkCmdSetDepthBias(cb, constantFactor, clamp, slopeFactor);
}

void VnDecoder::handleCmdCopyBuffer(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t srcId = r.readU64(), dstId = r.readU64();
    uint32_t regionCount = r.readU32();
    std::vector<VkBufferCopy> regions(regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        regions[i].srcOffset = r.readU64();
        regions[i].dstOffset = r.readU64();
        regions[i].size = r.readU64();
    }
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkBuffer src = lookup(buffers_, srcId), dst = lookup(buffers_, dstId);
    if (!cb || !src || !dst) {
        static int cpSkip = 0;
        if (cpSkip++ < 5)
            fprintf(stderr, "[Decoder] CopyBuffer SKIP: cb=%p src=%llu(%p) dst=%llu(%p)\n",
                    (void*)cb, (unsigned long long)srcId, (void*)src,
                    (unsigned long long)dstId, (void*)dst);
        return;
    }

    vkCmdCopyBuffer(cb, src, dst, regionCount, regions.data());
}

void VnDecoder::handleCmdCopyImage(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t srcImgId = r.readU64();
    uint32_t srcLayout = r.readU32();
    uint64_t dstImgId = r.readU64();
    uint32_t dstLayout = r.readU32();
    uint32_t regionCount = r.readU32();
    traceAccess("copy-src",srcImgId,false);
    traceAccess("copy-dst",dstImgId,false);
    std::vector<VkImageCopy> regions(regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        regions[i].srcSubresource.aspectMask = r.readU32();
        regions[i].srcSubresource.mipLevel = r.readU32();
        regions[i].srcSubresource.baseArrayLayer = r.readU32();
        regions[i].srcSubresource.layerCount = r.readU32();
        regions[i].srcOffset.x = r.readI32();
        regions[i].srcOffset.y = r.readI32();
        regions[i].srcOffset.z = r.readI32();
        regions[i].dstSubresource.aspectMask = r.readU32();
        regions[i].dstSubresource.mipLevel = r.readU32();
        regions[i].dstSubresource.baseArrayLayer = r.readU32();
        regions[i].dstSubresource.layerCount = r.readU32();
        regions[i].dstOffset.x = r.readI32();
        regions[i].dstOffset.y = r.readI32();
        regions[i].dstOffset.z = r.readI32();
        regions[i].extent.width = r.readU32();
        regions[i].extent.height = r.readU32();
        regions[i].extent.depth = r.readU32();
    }
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkImage src = lookup(images_, srcImgId);
    VkImage dst = lookup(images_, dstImgId);
    static int ciLog = 0;
    if (ciLog++ < 10)
        fprintf(stderr, "[Decoder] CopyImage: src=%llu(%p) dst=%llu(%p) regions=%u %ux%u\n",
                (unsigned long long)srcImgId, (void*)src,
                (unsigned long long)dstImgId, (void*)dst, regionCount,
                regionCount>0 ? regions[0].extent.width : 0,
                regionCount>0 ? regions[0].extent.height : 0);
    if (!cb || !src || !dst) {
        if (ciLog <= 10)
            fprintf(stderr, "[Decoder] CopyImage SKIP: cb=%p src=%p dst=%p\n", (void*)cb, (void*)src, (void*)dst);
        return;
    }
    vkCmdCopyImage(cb, src, static_cast<VkImageLayout>(srcLayout),
                   dst, static_cast<VkImageLayout>(dstLayout),
                   regionCount, regions.data());
}

void VnDecoder::handleCmdBlitImage(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t srcImgId = r.readU64();
    uint32_t srcLayout = r.readU32();
    uint64_t dstImgId = r.readU64();
    uint32_t dstLayout = r.readU32();
    uint32_t regionCount = r.readU32();
    std::vector<VkImageBlit> regions(regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        regions[i].srcSubresource.aspectMask = r.readU32();
        regions[i].srcSubresource.mipLevel = r.readU32();
        regions[i].srcSubresource.baseArrayLayer = r.readU32();
        regions[i].srcSubresource.layerCount = r.readU32();
        for (int j = 0; j < 2; j++) {
            regions[i].srcOffsets[j].x = r.readI32();
            regions[i].srcOffsets[j].y = r.readI32();
            regions[i].srcOffsets[j].z = r.readI32();
        }
        regions[i].dstSubresource.aspectMask = r.readU32();
        regions[i].dstSubresource.mipLevel = r.readU32();
        regions[i].dstSubresource.baseArrayLayer = r.readU32();
        regions[i].dstSubresource.layerCount = r.readU32();
        for (int j = 0; j < 2; j++) {
            regions[i].dstOffsets[j].x = r.readI32();
            regions[i].dstOffsets[j].y = r.readI32();
            regions[i].dstOffsets[j].z = r.readI32();
        }
    }
    uint32_t filter = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkImage src = lookup(images_, srcImgId);
    VkImage dst = lookup(images_, dstImgId);
    static int blitLog = 0;
    if (blitLog++ < 5)
        fprintf(stderr, "[Decoder] BlitImage: src=%llu(%p) dst=%llu(%p) regions=%u filter=%u\n",
                (unsigned long long)srcImgId, (void*)src,
                (unsigned long long)dstImgId, (void*)dst, regionCount, filter);
    if (!cb || !src || !dst) return;
    vkCmdBlitImage(cb, src, static_cast<VkImageLayout>(srcLayout),
                   dst, static_cast<VkImageLayout>(dstLayout),
                   regionCount, regions.data(), static_cast<VkFilter>(filter));
}

void VnDecoder::handleCmdResolveImage(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t srcImgId = r.readU64();
    uint32_t srcLayout = r.readU32();
    uint64_t dstImgId = r.readU64();
    uint32_t dstLayout = r.readU32();
    uint32_t regionCount = r.readU32();
    std::vector<VkImageResolve> regions(regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        regions[i].srcSubresource.aspectMask = r.readU32();
        regions[i].srcSubresource.mipLevel = r.readU32();
        regions[i].srcSubresource.baseArrayLayer = r.readU32();
        regions[i].srcSubresource.layerCount = r.readU32();
        regions[i].srcOffset.x = r.readI32();
        regions[i].srcOffset.y = r.readI32();
        regions[i].srcOffset.z = r.readI32();
        regions[i].dstSubresource.aspectMask = r.readU32();
        regions[i].dstSubresource.mipLevel = r.readU32();
        regions[i].dstSubresource.baseArrayLayer = r.readU32();
        regions[i].dstSubresource.layerCount = r.readU32();
        regions[i].dstOffset.x = r.readI32();
        regions[i].dstOffset.y = r.readI32();
        regions[i].dstOffset.z = r.readI32();
        regions[i].extent.width = r.readU32();
        regions[i].extent.height = r.readU32();
        regions[i].extent.depth = r.readU32();
    }
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkImage src = lookup(images_, srcImgId);
    VkImage dst = lookup(images_, dstImgId);
    static int riLog = 0;
    if (riLog++ < 10)
        fprintf(stderr, "[Decoder] ResolveImage: src=%llu(%p) dst=%llu(%p) regions=%u %ux%u\n",
                (unsigned long long)srcImgId, (void*)src,
                (unsigned long long)dstImgId, (void*)dst, regionCount,
                regionCount>0 ? regions[0].extent.width : 0,
                regionCount>0 ? regions[0].extent.height : 0);
    if (!cb || !src || !dst) {
        if (riLog <= 10)
            fprintf(stderr, "[Decoder] ResolveImage SKIP: cb=%p src=%p dst=%p\n", (void*)cb, (void*)src, (void*)dst);
        return;
    }
    vkCmdResolveImage(cb, src, static_cast<VkImageLayout>(srcLayout),
                      dst, static_cast<VkImageLayout>(dstLayout),
                      regionCount, regions.data());
}

void VnDecoder::freeUpload(CopyStagingBuf& buf) {
    if (buf.mapped) vkUnmapMemory(device_, buf.memory);
    if (buf.buffer) vkDestroyBuffer(device_, buf.buffer, nullptr);
    if (buf.memory) vkFreeMemory(device_, buf.memory, nullptr);
    buf = {};
}

bool VnDecoder::ensureCopyStagingBuf(UploadArena& arena, VkDeviceSize needed) {
    auto& buf = arena.current;
    if (buf.buffer && buf.capacity >= arena.used + needed) return true;
    if (buf.buffer) arena.retired.push_back(buf);
    buf = {};
    arena.used = 0;
    // Small uploads share chunks. Avoid doubling multi-megabyte textures.
    VkDeviceSize cap = (needed + 0xFFFFF) & ~VkDeviceSize(0xFFFFF);

    VkBufferCreateInfo bufInfo{};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = cap;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device_, &bufInfo, nullptr, &buf.buffer) != VK_SUCCESS) return false;

    VkMemoryRequirements memReq;
    vkGetBufferMemoryRequirements(device_, buf.buffer, &memReq);

    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(physDevice_, &memProps);
    uint32_t memType = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((memReq.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags &
             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            memType = i;
            break;
        }
    }
    if (memType == UINT32_MAX) {
        vkDestroyBuffer(device_, buf.buffer, nullptr);
        buf.buffer = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = memType;
    if (vkAllocateMemory(device_, &allocInfo, nullptr, &buf.memory) != VK_SUCCESS) {
        vkDestroyBuffer(device_, buf.buffer, nullptr);
        buf.buffer = VK_NULL_HANDLE;
        return false;
    }
    if (vkBindBufferMemory(device_, buf.buffer, buf.memory, 0) != VK_SUCCESS ||
        vkMapMemory(device_, buf.memory, 0, cap, 0, &buf.mapped) != VK_SUCCESS) {
        freeUpload(buf);
        return false;
    }
    buf.capacity = cap;
    return true;
}

// ANGLE staging readback. Start with one color layer of a 2D image.
void VnDecoder::downloadCommand(VnStreamReader& r, uint32_t cmdSize) {
    if ((cmdSize != 72 && cmdSize != 76) || r.remaining() < cmdSize-8) { error_=true; return; }
    auto c=r.readU64(), src=r.readU64(), dst=r.readU64();
    auto layout=VkImageLayout(r.readU32());
    VkBufferImageCopy region{};
    region.bufferOffset=r.readU64();
    region.bufferRowLength=r.readU32();
    region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,r.readU32(),r.readU32(),1};
    region.imageOffset={r.readI32(),r.readI32(),0};
    region.imageExtent={r.readU32(),r.readU32(),1};
    if(cmdSize==76) region.imageSubresource.aspectMask=r.readU32();
    auto cb=lookup(commandBuffers_,c);
    auto img=lookup(images_,src);
    auto buf=lookup(buffers_,dst);
    auto binding=bufferBindings_.find(dst);
    auto extent=imageSizes_.find(src);
    auto fmt=imageFormats_.find(src);
    uint32_t w=region.imageExtent.width, h=region.imageExtent.height;
    uint32_t row=region.bufferRowLength ? region.bufferRowLength : w;
    if (!cb || !img || !buf || binding==bufferBindings_.end() || fmt==imageFormats_.end() ||
        extent==imageSizes_.end() || !w || !h || w>16384 || h>16384 || row<w || row>65536 ||
        region.imageOffset.x<0 || region.imageOffset.y<0 ||
        uint64_t(region.imageOffset.x)+w>extent->second.width ||
        uint64_t(region.imageOffset.y)+h>extent->second.height ||
        (layout!=VK_IMAGE_LAYOUT_GENERAL && layout!=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)) {
        error_=true; return;
    }
    auto f=fmt->second;
    unsigned bpp = (f>=VK_FORMAT_R8G8B8A8_UNORM && f<=VK_FORMAT_B8G8R8A8_SRGB) ? 4 :
                   (f>=VK_FORMAT_R8_UNORM && f<=VK_FORMAT_R8_SRGB) ? 1 :
                   (f>=VK_FORMAT_R8G8_UNORM && f<=VK_FORMAT_R8G8_SRGB) ? 2 :
                   f==VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 0;
    if(cmdSize==76){
        auto asp=region.imageSubresource.aspectMask;
        auto v=videoImages.find(src);
        unsigned uv=asp==VK_IMAGE_ASPECT_PLANE_1_BIT;
        if(v==videoImages.end() || !v->second.bound || (!uv && asp!=VK_IMAGE_ASPECT_PLANE_0_BIT) ||
            region.imageSubresource.baseArrayLayer>=v->second.layers || region.imageSubresource.mipLevel ||
            uint64_t(region.imageOffset.x)+w>(extent->second.width>>uv) ||
            uint64_t(region.imageOffset.y)+h>(extent->second.height>>uv)){error_=true;return;}
        bpp=(f==VK_FORMAT_G8_B8R8_2PLANE_420_UNORM?1u:2u)<<uv;
    }
    uint64_t span=(uint64_t(row)*(h-1)+w)*bpp;
    auto size=downloadBufferSizes.at(dst);
    if (!bpp || w*uint64_t(h)*bpp>(cmdSize==76?20:12)*1024u*1024u || region.bufferOffset>size ||
        span>size-region.bufferOffset || cbDownloads[c].size()>=256) {
        fprintf(stderr,"[Download] unsupported format=%u or extent=%ux%u\n",f,w,h);
        error_=true; return;
    }
    auto b=binding->second;
    auto m=memoryInfo_.find(b.memoryId);
    if (m==memoryInfo_.end() || b.memoryOffset>m->second.size ||
        size>m->second.size-b.memoryOffset) { error_=true; return; }
    vkCmdCopyImageToBuffer(cb,img,layout,buf,1,&region);
    cbDownloads[c].push_back({BridgeDownload::tag,w*bpp,row*bpp,h,b.memoryId,b.memoryOffset+region.bufferOffset});
}

#include <lz4.h>
bool VnDecoder::finishDownloads() {
    if (vkQueueWaitIdle(graphicsQueue_) != VK_SUCCESS) return false;
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(physDevice_,&props);
    std::vector<uint8_t> packed;
    size_t total=0;
    for (auto d : submittedDownloads) {
        auto m=memoryInfo_.find(d.memory);
        if (m==memoryInfo_.end()) return false;
        auto flags=props.memoryTypes[m->second.type].propertyFlags;
        if (!(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
        if (!(flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) return false;
        auto &base=persistentMaps_[d.memory];
        if (!base && vkMapMemory(device_,lookup(deviceMemories_,d.memory),0,VK_WHOLE_SIZE,0,&base)!=VK_SUCCESS) return false;
        int bytes=int(d.widthBytes*d.height);
        if ((total+=bytes)>64*1024*1024) return false;
        auto data=static_cast<const uint8_t*>(base)+d.offset;
        if (d.pitch!=d.widthBytes) {
            packed.resize(bytes);
            for (uint32_t y=0;y<d.height;y++)
                memcpy(packed.data()+y*d.widthBytes,data+size_t(y)*d.pitch,d.widthBytes);
            data=packed.data();
        }
        auto& pkt=downloadPackets.emplace_back(sizeof(d)+LZ4_compressBound(bytes));
        memcpy(pkt.data(),&d,sizeof(d));
        int n=LZ4_compress_fast((const char*)data,(char*)pkt.data()+sizeof(d),bytes,LZ4_compressBound(bytes),4);
        if (n<=0) return false;
        pkt.resize(sizeof(d)+n);
    }
    return true;
}

void VnDecoder::handleCmdCopyBufferToImage(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t srcBufId = r.readU64(), dstImgId = r.readU64();
    uint32_t dstLayout = r.readU32();
    uint32_t regionCount = r.readU32();
    std::vector<VkBufferImageCopy> regions(regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        regions[i].bufferOffset = r.readU32();
        regions[i].bufferRowLength = r.readU32();
        regions[i].bufferImageHeight = r.readU32();
        regions[i].imageSubresource.aspectMask = r.readU32();
        regions[i].imageSubresource.mipLevel = r.readU32();
        regions[i].imageSubresource.baseArrayLayer = r.readU32();
        regions[i].imageSubresource.layerCount = r.readU32();
        regions[i].imageOffset.x = r.readI32();
        regions[i].imageOffset.y = r.readI32();
        regions[i].imageOffset.z = r.readI32();
        regions[i].imageExtent.width = r.readU32();
        regions[i].imageExtent.height = r.readU32();
        regions[i].imageExtent.depth = r.readU32();
    }
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkBuffer srcBuf = lookup(buffers_, srcBufId);
    VkImage dstImg = lookup(images_, dstImgId);
    static int copyLog = 0;
    if (copyLog < 30) {
        copyLog++;
        fprintf(stderr, "[Decoder] CopyBufToImg: cb=%llu(%p) srcBuf=%llu(%p) dstImg=%llu(%p) regions=%u %ux%u dstLayout=%u bufOff=%llu\n",
                (unsigned long long)cbId, (void*)cb,
                (unsigned long long)srcBufId, (void*)srcBuf,
                (unsigned long long)dstImgId, (void*)dstImg, regionCount,
                regionCount>0 ? regions[0].imageExtent.width : 0,
                regionCount>0 ? regions[0].imageExtent.height : 0,
                dstLayout,
                regionCount>0 ? (unsigned long long)regions[0].bufferOffset : 0ULL);
        copyLog++;
    }
    if (!cb || !srcBuf || !dstImg) {
        fprintf(stderr, "[Decoder] CopyBufToImg SKIP: cb=%p srcBuf=%llu(%p) dstImg=%llu(%p)\n",
                (void*)cb, (unsigned long long)srcBufId, (void*)srcBuf,
                (unsigned long long)dstImgId, (void*)dstImg);
        return;
    }

    // Use original buffer directly (non-inline CBI is rare; inline path handles most textures)
    vkCmdCopyBufferToImage(cb, srcBuf, dstImg, static_cast<VkImageLayout>(dstLayout),
                           regionCount, regions.data());
}

void VnDecoder::handleCopyBufToImgInline(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t dstImgId = r.readU64();
    uint32_t dstLayout = r.readU32();
    uint32_t regionCount = r.readU32();
    std::vector<VkBufferImageCopy> regions(regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        regions[i].bufferOffset = r.readU32();
        regions[i].bufferRowLength = r.readU32();
        regions[i].bufferImageHeight = r.readU32();
        regions[i].imageSubresource.aspectMask = r.readU32();
        regions[i].imageSubresource.mipLevel = r.readU32();
        regions[i].imageSubresource.baseArrayLayer = r.readU32();
        regions[i].imageSubresource.layerCount = r.readU32();
        regions[i].imageOffset.x = r.readI32();
        regions[i].imageOffset.y = r.readI32();
        regions[i].imageOffset.z = r.readI32();
        regions[i].imageExtent.width = r.readU32();
        regions[i].imageExtent.height = r.readU32();
        regions[i].imageExtent.depth = r.readU32();
    }
    uint32_t dataSize = r.readU32();

    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkImage dstImg = lookup(images_, dstImgId);
    if (!cb || !dstImg || dataSize == 0) {
        r.skip(dataSize);
        return;
    }

    // Write inline pixel data to staging arena, then CopyBufferToImage from staging.
    // Data is embedded in the command stream — immune to WriteMemory overwrites.
    auto& arena = uploads_[cbId];
    if (!ensureCopyStagingBuf(arena, dataSize)) {
        error_ = true;
        return;
    }
    auto& buf = arena.current;
    VkDeviceSize arenaOff = arena.used;
    r.readBytes((uint8_t*)buf.mapped + arenaOff, dataSize);
    arena.used = (arenaOff + dataSize + 255) & ~VkDeviceSize(255);

    // Adjust region bufferOffsets to point into staging arena
    for (uint32_t i = 0; i < regionCount; i++)
        regions[i].bufferOffset += arenaOff;

    vkCmdCopyBufferToImage(cb, buf.buffer, dstImg,
                           static_cast<VkImageLayout>(dstLayout),
                           regionCount, regions.data());
}

void VnDecoder::handleCmdUpdateBuffer(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t bufId = r.readU64();
    uint64_t offset = r.readU64();
    uint64_t dataSize = r.readU64();
    std::vector<uint8_t> data(dataSize);
    r.readBytes(data.data(), dataSize);
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkBuffer buf = lookup(buffers_, bufId);
    if (!cb || !buf) return;
    vkCmdUpdateBuffer(cb, buf, offset, dataSize, data.data());
}

void VnDecoder::handleCmdDraw(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t vertexCount = r.readU32();
    uint32_t instanceCount = r.readU32();
    uint32_t firstVertex = r.readU32();
    uint32_t firstInstance = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (!cb || !cbIsSwapchain_.count(cbId)) return;
    vkCmdDraw(cb, vertexCount, instanceCount, firstVertex, firstInstance);
}

void VnDecoder::handleCmdDispatch(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint32_t groupCountX = r.readU32();
    uint32_t groupCountY = r.readU32();
    uint32_t groupCountZ = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    if (!cb) return;
    vkCmdDispatch(cb, groupCountX, groupCountY, groupCountZ);
}

void VnDecoder::handleCmdDispatchIndirect(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t bufId = r.readU64();
    uint64_t offset = r.readU64();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkBuffer buf = lookup(buffers_, bufId);
    if (!cb || !buf) return;
    vkCmdDispatchIndirect(cb, buf, offset);
}

void VnDecoder::handleCmdFillBuffer(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t bufId = r.readU64();
    uint64_t offset = r.readU64();
    uint64_t size = r.readU64();
    uint32_t data = r.readU32();
    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkBuffer buf = lookup(buffers_, bufId);
    if (!cb || !buf) return;
    vkCmdFillBuffer(cb, buf, offset, size, data);
}

void VnDecoder::handleCmdPushConstants(VnStreamReader& r) {
    uint64_t cbId = r.readU64();
    uint64_t layoutId = r.readU64();
    uint32_t stageFlags = r.readU32();
    uint32_t offset = r.readU32();
    uint32_t size = r.readU32();
    std::vector<uint8_t> data(size);
    r.readBytes(data.data(), size);

    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkPipelineLayout layout = lookup(pipelineLayouts_, layoutId);
    if (!cb || !layout) return;
    vkCmdPushConstants(cb, layout, stageFlags, offset, size, data.data());
}

// --- Sync ---

void VnDecoder::handleCreateSemaphore(VnStreamReader& r, uint32_t cmdSize) {
    VnDecode_vkCreateSemaphore a;
    vn_decode_vkCreateSemaphore(&r, &a);

    VkSemaphoreCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    info.flags = a.pCreateInfo_flags;
    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    if (cmdSize == 36) {
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        type.initialValue = r.readU64();
        info.pNext = &type;
    }
    VkSemaphore sem;
    if (vkCreateSemaphore(device_, &info, nullptr, &sem) != VK_SUCCESS) {
        error_ = true;
        return;
    }
    store(semaphores_, a.pSemaphore, sem);
}

void VnDecoder::handleCreateFence(VnStreamReader& r) {
    VnDecode_vkCreateFence a;
    vn_decode_vkCreateFence(&r, &a);

    VkFenceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    info.flags = a.pCreateInfo_flags;
    VkFence fence;
    if (vkCreateFence(device_, &info, nullptr, &fence) != VK_SUCCESS) {
        error_ = true;
        return;
    }
    store(fences_, a.pFence, fence);
}

void VnDecoder::flushPendingSubmits(VkSemaphore waitSem, VkSemaphore sigSem, VkFence userFence, uint64_t waitValue, uint64_t signalValue) {
    // Only skip if there is truly nothing to submit.
    if (pendingSubmitCBs_.empty() && waitSem == VK_NULL_HANDLE &&
        sigSem == VK_NULL_HANDLE && userFence == VK_NULL_HANDLE)
        return;

    std::vector<VkCommandBuffer> cbs;
    cbs.reserve(pendingSubmitCBs_.size());
    for (auto& p : pendingSubmitCBs_) cbs.push_back(p.cb);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    info.commandBufferCount = (uint32_t)cbs.size();
    info.pCommandBuffers = cbs.data();
    if (waitSem) {
        info.waitSemaphoreCount = 1;
        info.pWaitSemaphores = &waitSem;
        info.pWaitDstStageMask = &waitStage;
    }
    if (sigSem) {
        info.signalSemaphoreCount = 1;
        info.pSignalSemaphores = &sigSem;
    }

    VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    if (waitValue || signalValue) {
        timeline.waitSemaphoreValueCount = info.waitSemaphoreCount;
        timeline.pWaitSemaphoreValues = &waitValue;
        timeline.signalSemaphoreValueCount = info.signalSemaphoreCount;
        timeline.pSignalSemaphoreValues = &signalValue;
        info.pNext = &timeline;
    }

    // Allocate one batch fence to cover all CBs in this submit.
    VkFence batchFence = allocateFence();
    if (!batchFence) { error_ = true; return; }
    VkResult result = vkQueueSubmit(graphicsQueue_, 1, &info, batchFence);
    if (result != VK_SUCCESS) {
        fprintf(stderr, "[Decoder] BatchSubmit FAILED! result=%d\n", (int)result);
        recordVkError(result, "BatchSubmit");
        error_ = true;
    }

    // Mark all CBs in the batch with null per-CB fence; they use lastBatchFence_ instead.
    // (BeginCommandBuffer falls back to lastBatchFence_ when per-CB fence is null.)
    for (auto& p : pendingSubmitCBs_) {
        auto it = cbLastFence_.find(p.cbId);
        if (it != cbLastFence_.end() && it->second != VK_NULL_HANDLE)
            recycleFence(it->second);  // only recycle valid handles
        cbLastFence_[p.cbId] = VK_NULL_HANDLE;
    }
    // Only the latest fence is needed for waits on this queue. Never reset
    // a previous fence until the driver reports that its submit has finished.
    if (lastBatchFence_) submittedFences_.push(lastBatchFence_);
    while (!submittedFences_.empty() &&
           vkGetFenceStatus(device_, submittedFences_.front()) == VK_SUCCESS) {
        recycleFence(submittedFences_.front());
        submittedFences_.pop();
    }
    lastBatchFence_ = batchFence;
    lastBatchWaitPending_ = true;

    pendingSubmitCBs_.clear();

    // Signal the stream-side fence if provided.
    // vkQueueSubmit only accepts one fence per call, so we use a separate empty submit.
    // Queued after the main batch, it signals userFence once all prior GPU work completes.
    if (userFence != VK_NULL_HANDLE) {
        VkSubmitInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        VkResult fr = vkQueueSubmit(graphicsQueue_, 1, &fenceInfo, userFence);
        if (fr != VK_SUCCESS) {
            fprintf(stderr, "[Decoder] FenceSubmit FAILED! result=%d\n", (int)fr);
            recordVkError(fr, "FenceSubmit");
        }
    }
}

void VnDecoder::handleQueueSubmit(VnStreamReader& r, uint32_t cmdSize) {
    uint64_t queueId = r.readU64();
    uint64_t cbId = r.readU64();
    uint64_t waitSemId = r.readU64();
    uint64_t signalSemId = r.readU64();
    uint64_t fenceId = r.readU64();

    VkCommandBuffer cb = lookup(commandBuffers_, cbId);
    VkSemaphore waitSem = lookup(semaphores_, waitSemId);
    VkSemaphore sigSem = lookup(semaphores_, signalSemId);
    VkFence fence = lookup(fences_, fenceId);

    uint64_t waitValue = cmdSize == 64 ? r.readU64() : 0;
    uint64_t signalValue = cmdSize == 64 ? r.readU64() : 0;
    auto dl = cbDownloads.find(cbId);
    if (dl != cbDownloads.end())
        submittedDownloads.insert(submittedDownloads.end(),dl->second.begin(),dl->second.end());
    // Semaphore signal tracking: mark sigSem as pending-signal so future waitSem can proceed.
    if (signalSemId != 0)
        semPendingSignal_.insert(signalSemId);

    // If waitSem was never put in pending-signal state (i.e., nobody called sigSem or
    // vkAcquireNextImageKHR with it), the GPU would deadlock waiting for it.
    // This happens with ICD acquire semaphores that are silently dropped by icd_vkAcquireNextImageKHR.
    // Skip the wait to avoid GPU stalls.
    if (waitSemId != 0 && waitSem != VK_NULL_HANDLE) {
        if (semPendingSignal_.count(waitSemId) == 0) {
            waitSem = VK_NULL_HANDLE;  // suppress the wait — semaphore was never signaled
            waitSemId = 0;
        } else {
            semPendingSignal_.erase(waitSemId);  // consumed
        }
    }

    bool hasSync = (waitSem != VK_NULL_HANDLE || sigSem != VK_NULL_HANDLE ||
                    fence != VK_NULL_HANDLE || waitSemId != 0);

    if (!hasSync) {
        // No synchronization primitives — collect for batch submission.
        // The ICD splits a multi-CB vkQueueSubmit into individual cmdQueueSubmit
        // commands. Without batching, the host submits them as separate
        // vkQueueSubmit calls, which have no ordering guarantee in the Vulkan spec.
        // Collecting and submitting together in one call restores ordering.
        if (cb) pendingSubmitCBs_.push_back({cbId, cb});
        return;
    }

    // Has synchronization — flush any pending CBs first, then submit this one.
    // Add current CB to the batch so it's submitted together with the pending ones.
    if (cb) pendingSubmitCBs_.push_back({cbId, cb});
    flushPendingSubmits(waitSem, sigSem, fence, waitValue, signalValue);
}

void VnDecoder::handleWaitForFences(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint32_t fenceCount = r.readU32();
    std::vector<VkFence> fences(fenceCount);
    for (uint32_t i = 0; i < fenceCount; i++)
        fences[i] = lookup(fences_, r.readU64());
    uint32_t waitAll = r.readU32();
    uint64_t timeout = r.readU64();
    (void)deviceId;
    // Remove null fences (unknown IDs)
    fences.erase(std::remove(fences.begin(), fences.end(), VK_NULL_HANDLE), fences.end());
    if (!fences.empty()) {
        // Cap timeout to 5s in replay mode to prevent infinite GPU deadlock hangs.
        // In live mode the guest drives the pace; in replay the GPU may deadlock
        // on a semaphore that was never re-signaled (acquire-sem reuse across frames).
        const uint64_t MAX_WAIT = 5000000000ULL; // 5s
        if (timeout > MAX_WAIT) timeout = MAX_WAIT;
        VkResult wr = vkWaitForFences(device_, (uint32_t)fences.size(), fences.data(),
                        waitAll ? VK_TRUE : VK_FALSE, timeout);
        if (wr == VK_TIMEOUT)
            fprintf(stderr, "[Decoder] WaitForFences TIMEOUT (GPU deadlock?)\n");
    }
}

void VnDecoder::handleResetFences(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint32_t fenceCount = r.readU32();
    std::vector<VkFence> fences(fenceCount);
    for (uint32_t i = 0; i < fenceCount; i++)
        fences[i] = lookup(fences_, r.readU64());
    (void)deviceId;
    fences.erase(std::remove(fences.begin(), fences.end(), VK_NULL_HANDLE), fences.end());
    if (!fences.empty())
        vkResetFences(device_, (uint32_t)fences.size(), fences.data());
}

// --- Bridge-specific: swapchain ---

void VnDecoder::handleBridgeCreateSwapchain(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t scId = r.readU64();
    uint32_t width = r.readU32();
    uint32_t height = r.readU32();
    uint32_t imageCount = r.readU32();
    (void)deviceId;

    // Offscreen render-target pool.
    //
    // Why: frames go to the guest via readback → LZ4 → TCP → GDI blit. We
    // never used the swapchain image for actual presentation, only as a
    // render target. The real VkSurface/VkSwapchain path pulled in NVIDIA
    // driver surface-revalidation logic that is fragile under rapid resize
    // and triggered VK_ERROR_DEVICE_LOST. A plain VkImage pool gives the
    // same RT semantics with none of that exposure.
    //
    // What it costs: host window doesn't show real-time render (always was
    // optional — main display path is guest-side blit). vkAcquireNextImage
    // becomes a simple ring rotate; vkQueuePresent becomes a no-op.
    HostSwapchain sc{};
    // Hardcoded format that DXVK D3D11 backbuffer overwhelmingly uses; with
    // MUTABLE_FORMAT_BIT, ImageViews can pick any compatible format anyway.
    sc.format = VK_FORMAT_B8G8R8A8_UNORM;
    sc.extent = { width, height };
    sc.currentImageIndex = 0;

    // Mutable format list — DXVK creates SRGB views on UNORM images and
    // vice versa. Must declare the compatible formats up front.
    VkFormat viewFormats[2] = { sc.format, VK_FORMAT_B8G8R8A8_SRGB };
    VkImageFormatListCreateInfo fmtList{};
    fmtList.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
    fmtList.viewFormatCount = 2;
    fmtList.pViewFormats = viewFormats;

    // Query memory properties once for finding device-local memory type
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(physDevice_, &memProps);

    sc.images.resize(imageCount);
    sc.imageMems.resize(imageCount);
    sc.imageViews.resize(imageCount);

    fprintf(stderr, "[Decoder] CreateSwapchain (offscreen RT pool): scId=%llu extent=%ux%u imageCount=%u fmt=%u\n",
            (unsigned long long)scId, width, height, imageCount, (unsigned)sc.format);

    for (uint32_t i = 0; i < imageCount; i++) {
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.pNext = &fmtList;
        ici.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = sc.format;
        ici.extent = { width, height, 1 };
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                  | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                  | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                  | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (vkCreateImage(device_, &ici, nullptr, &sc.images[i]) != VK_SUCCESS) {
            fprintf(stderr, "[Decoder] CreateSwapchain: vkCreateImage[%u] FAILED\n", i);
            error_ = true;
            return;
        }

        VkMemoryRequirements memReq;
        vkGetImageMemoryRequirements(device_, sc.images[i], &memReq);

        uint32_t memType = UINT32_MAX;
        for (uint32_t t = 0; t < memProps.memoryTypeCount; t++) {
            if ((memReq.memoryTypeBits & (1u << t)) &&
                (memProps.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                memType = t;
                break;
            }
        }
        if (memType == UINT32_MAX) {
            fprintf(stderr, "[Decoder] CreateSwapchain: no DEVICE_LOCAL memory type for image[%u]\n", i);
            error_ = true;
            return;
        }

        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = memReq.size;
        ai.memoryTypeIndex = memType;
        if (vkAllocateMemory(device_, &ai, nullptr, &sc.imageMems[i]) != VK_SUCCESS) {
            fprintf(stderr, "[Decoder] CreateSwapchain: vkAllocateMemory[%u] FAILED (size=%llu)\n",
                    i, (unsigned long long)memReq.size);
            error_ = true;
            return;
        }
        vkBindImageMemory(device_, sc.images[i], sc.imageMems[i], 0);

        // Sentinel registration — DXVK uses these IDs to refer to swapchain
        // images in subsequent commands (CreateImageView, descriptor binding).
        store(images_, vdv::swapImage(scopedSwapImages ? scId : 0, i), sc.images[i]);

        // Default imageView (the one host uses internally when BeginRendering
        // sees view-id 0, see lookup-with-fallback paths).
        VkImageViewCreateInfo ivi{};
        ivi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivi.image = sc.images[i];
        ivi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivi.format = sc.format;
        ivi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        if (vkCreateImageView(device_, &ivi, nullptr, &sc.imageViews[i]) != VK_SUCCESS) {
            fprintf(stderr, "[Decoder] CreateSwapchain: vkCreateImageView[%u] FAILED\n", i);
            error_ = true;
            return;
        }
    }

    // One-shot transition UNDEFINED → PRESENT_SRC_KHR for all images. DXVK
    // assumes swapchain images are in PRESENT_SRC_KHR layout between frames
    // and emits barriers PRESENT_SRC_KHR → COLOR_ATTACHMENT_OPTIMAL → ...
    // → PRESENT_SRC_KHR. Our readback path also assumes PRESENT_SRC_KHR.
    // Without this transition, the first frame's barrier would have a
    // mismatched oldLayout (UNDEFINED vs declared PRESENT_SRC_KHR), which
    // is legal but means "contents are undefined" — fine for frame 0.
    // Doing it explicitly is cleaner.
    if (!commandPools_.empty()) {
        VkCommandPool pool = commandPools_.begin()->second;
        VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        if (vkAllocateCommandBuffers(device_, &cai, &cb) == VK_SUCCESS && cb) {
            VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cb, &bi);
            std::vector<VkImageMemoryBarrier> barriers(imageCount);
            for (uint32_t i = 0; i < imageCount; i++) {
                barriers[i] = {};
                barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                barriers[i].srcAccessMask = 0;
                barriers[i].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                barriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                barriers[i].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barriers[i].image = sc.images[i];
                barriers[i].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            }
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                                 0, nullptr, 0, nullptr,
                                 (uint32_t)barriers.size(), barriers.data());
            vkEndCommandBuffer(cb);
            VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cb;
            VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
            VkFence fence = VK_NULL_HANDLE;
            if (vkCreateFence(device_, &fci, nullptr, &fence) == VK_SUCCESS) {
                vkQueueSubmit(graphicsQueue_, 1, &si, fence);
                vkWaitForFences(device_, 1, &fence, VK_TRUE, 500'000'000ull);
                vkDestroyFence(device_, fence, nullptr);
            }
            vkFreeCommandBuffers(device_, pool, 1, &cb);
        }
    }

    store(swapchains_, scId, sc);
}

void VnDecoder::handleBridgeDestroySwapchain(VnStreamReader& r) {
    uint64_t scId = r.readU64();
    auto it = swapchains_.find(scId);
    if (it == swapchains_.end()) {
        fprintf(stderr, "[Decoder] DestroySwapchain: scId=%llu NOT FOUND (already gone?)\n",
                (unsigned long long)scId);
        return;
    }

    uint64_t tStart = rtNowUs();
    auto t_us = [&]() -> uint64_t { return rtNowUs() - tStart; };

    fprintf(stderr, "[Decoder] DestroySwapchain scId=%llu: BEGIN extent=%ux%u images=%zu\n",
            (unsigned long long)scId,
            it->second.extent.width, it->second.extent.height, it->second.images.size());

    // STEP 1 (A1 fix): flush buffered command buffers BEFORE we touch swapchain
    // resources. handleQueueSubmit's no-sync path only appends to
    // pendingSubmitCBs_; without this flush, those CBs would later get
    // vkQueueSubmit'd referencing imageViews/images we've already destroyed,
    // causing the NVIDIA driver to dereference freed memory (host_crash.dmp:
    // RIP=0x22e15233680 loopne in nvoglv64 — jumped to freed callback).
    size_t pendingCBs = pendingSubmitCBs_.size();
    if (pendingCBs > 0) {
        fprintf(stderr, "[Decoder] DestroySwapchain scId=%llu: flushing %zu pending CBs [%llu us]\n",
                (unsigned long long)scId, pendingCBs, (unsigned long long)t_us());
        flushPendingSubmits(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    }

    // For pending presents: drop entries targeting THIS sc (we're destroying
    // it — no point presenting; flushPendingPresents would also call
    // vkAcquireNextImageKHR on the about-to-die sc, which can hang). Other
    // sc's pending presents stay (multi-sc scenarios).
    {
        size_t before = pendingPresents_.size();
        auto pit = std::remove_if(pendingPresents_.begin(), pendingPresents_.end(),
            [scId](const PendingPresent& pp) { return pp.scId == scId; });
        size_t dropped = pendingPresents_.end() - pit;
        pendingPresents_.erase(pit, pendingPresents_.end());
        if (dropped > 0)
            fprintf(stderr, "[Decoder] DestroySwapchain scId=%llu: dropped %zu pending presents (kept %zu for other sc) [%llu us]\n",
                    (unsigned long long)scId, dropped, before - dropped,
                    (unsigned long long)t_us());
    }

    // Re-fetch — flushPendingPresents may have updated currentImageIndex but
    // does not destroy the swapchain entry itself.
    HostSwapchain& sc = it->second;

    // STEP 2: complete deferred readback (D1 mitigation: 500ms timeout, was 1s).
    if (deferredReadbackSlot_ >= 0) {
        VkFence f = readbackFences_[deferredReadbackSlot_];
        if (f != VK_NULL_HANDLE) {
            VkResult rr = vkWaitForFences(device_, 1, &f, VK_TRUE, 500'000'000ull);
            if (rr != VK_SUCCESS)
                fprintf(stderr, "[Decoder] DestroySwapchain scId=%llu: deferred readback fence wait %d [%llu us]\n",
                        (unsigned long long)scId, (int)rr, (unsigned long long)t_us());
        }
        readbackSubmitted_[deferredReadbackSlot_] = false;
        deferredReadbackSlot_ = -1;
    }

    // STEP 3: drain GPU queue with bounded fence wait (D1 mitigation: 500ms,
    // was 2s — the worker thread is single-threaded, so any vk wait directly
    // blocks TCP recv → ICD send → entire game pipeline. With pending-CB flush
    // above, all required GPU work was *just* submitted; 500ms is plenty.
    fprintf(stderr, "[Decoder] DestroySwapchain scId=%llu: drain start [%llu us]\n",
            (unsigned long long)scId, (unsigned long long)t_us());
    {
        VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkFence drainFence = VK_NULL_HANDLE;
        if (vkCreateFence(device_, &fci, nullptr, &drainFence) == VK_SUCCESS) {
            VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
            VkResult sr = vkQueueSubmit(graphicsQueue_, 1, &si, drainFence);
            if (sr == VK_SUCCESS) {
                VkResult wr = vkWaitForFences(device_, 1, &drainFence, VK_TRUE,
                                              500'000'000ull);
                if (wr != VK_SUCCESS)
                    fprintf(stderr, "[Decoder] DestroySwapchain scId=%llu: drain fence wait %d [%llu us]\n",
                            (unsigned long long)scId, (int)wr, (unsigned long long)t_us());
            } else {
                fprintf(stderr, "[Decoder] DestroySwapchain scId=%llu: drain submit failed %d\n",
                        (unsigned long long)scId, (int)sr);
            }
            vkDestroyFence(device_, drainFence, nullptr);
        }
    }
    fprintf(stderr, "[Decoder] DestroySwapchain scId=%llu: drain done [%llu us]\n",
            (unsigned long long)scId, (unsigned long long)t_us());

    // STEP 4: destroy image views.
    for (size_t i = 0; i < sc.imageViews.size(); i++) {
        if (sc.imageViews[i])
            vkDestroyImageView(device_, sc.imageViews[i], nullptr);
    }

    // STEP 5: remove only this chain's sentinel image entries.
    for (uint32_t i = 0; i < sc.images.size(); i++) {
        const auto imageId = vdv::swapImage(scopedSwapImages ? scId : 0, i);
        images_.erase(imageId);
        imageLayouts_.erase(imageId);
    }

    for (auto it = cbIsSwapchain_.begin(); it != cbIsSwapchain_.end();) {
        if (it->second) it = cbIsSwapchain_.erase(it);
        else ++it;
    }

    // STEP 6: destroy images + free per-image memory. (Scheme X)
    // Was: vkDestroySwapchainKHR. Now we own the images explicitly so each
    // VkImage + its VkDeviceMemory needs its own destroy/free.
    fprintf(stderr, "[Decoder] DestroySwapchain scId=%llu: free %zu images [%llu us]\n",
            (unsigned long long)scId, sc.images.size(), (unsigned long long)t_us());
    for (size_t i = 0; i < sc.images.size(); i++) {
        if (sc.images[i])
            vkDestroyImage(device_, sc.images[i], nullptr);
        if (i < sc.imageMems.size() && sc.imageMems[i])
            vkFreeMemory(device_, sc.imageMems[i], nullptr);
    }

    lastPresentedImageIndex_ = UINT32_MAX;
    rbReady_ = -1;

    swapchains_.erase(it);
    fprintf(stderr, "[Decoder] DestroySwapchain scId=%llu: END [%llu us]\n",
            (unsigned long long)scId, (unsigned long long)t_us());
}

void VnDecoder::handleBridgeAcquireNextImage(VnStreamReader& r) {
    uint64_t scId = r.readU64();
    uint64_t semId = r.readU64();

    auto it = swapchains_.find(scId);
    if (it == swapchains_.end()) { error_ = true; return; }

    // Hidden windows advance their offscreen ring without presenting.
    if (!it->second.images.empty()) {
        it->second.currentImageIndex =
            (it->second.currentImageIndex + 1) % (uint32_t)it->second.images.size();
    }

    // The semaphore is still tracked so any later QueueSubmit wait can be
    // consumed cleanly (otherwise the GPU would wait on an unsignaled sem).
    if (semId != 0)
        semPendingSignal_.insert(semId);
}

void VnDecoder::handleBridgeQueuePresent(VnStreamReader& r, uint32_t cmdSize) {
    uint64_t queueId = r.readU64();
    uint64_t scId = r.readU64();
    uint64_t waitSemId = r.readU64();

    // Defer present to end of batch — the corresponding QueueSubmit may come later
    // in the stream due to multi-threaded encoding in the ICD.
    PendingPresent pp{queueId, scId, waitSemId};
    if (cmdSize == 32 + sizeof(pp.overlay.rect) && r.remaining() >= sizeof(pp.overlay.rect))
        r.readBytes(&pp.overlay.rect, sizeof(pp.overlay.rect));
    else if (cmdSize == 32 + sizeof(pp.overlay) && r.remaining() >= sizeof(pp.overlay))
        r.readBytes(&pp.overlay, sizeof(pp.overlay));
    pendingPresents_.push_back(pp);
}

void VnDecoder::handleGetBufferDeviceAddress(VnStreamReader& r) {
    uint64_t deviceId = r.readU64();
    uint64_t bufferId = r.readU64();
    (void)deviceId;

    VkBuffer buf = lookup(buffers_, bufferId);
    VkDeviceAddress addr = 0;
    if (buf) {
        VkBufferDeviceAddressInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        info.buffer = buf;
        addr = vkGetBufferDeviceAddress(device_, &info);
    }
    pendingBdaResults_.push_back({bufferId, addr});
}

void VnDecoder::handleBridgeRecordBDA(VnStreamReader& r) {
    uint64_t bufferId = r.readU64();
    uint64_t liveAddr = r.readU64();

    // Build live→replay mapping: look up this buffer's replay GPU address from AutoBDA.
    // Called during replay after BindBufferMemory (which populates replayBdaByBufferId_).
    auto it = replayBdaByBufferId_.find(bufferId);
    if (it != replayBdaByBufferId_.end()) {
        liveBdaToReplayBda_[liveAddr] = it->second;
        // Track if all BDA entries are identity (live==replay) — skip scanning if so
        if (liveAddr != it->second) bdaAllIdentical_ = false;
        fprintf(stderr, "[RecordBDA] buf=%llu live=0x%llx -> replay=0x%llx%s\n",
                (unsigned long long)bufferId, (unsigned long long)liveAddr,
                (unsigned long long)it->second,
                liveAddr == it->second ? "" : " PATCHING");
    } else {
        // Should not happen: BindBufferMemory always precedes vkGetBufferDeviceAddress
        fprintf(stderr, "[RecordBDA] buf=%llu live=0x%llx (no replay addr — BDA buffer not yet bound?)\n",
                (unsigned long long)bufferId, (unsigned long long)liveAddr);
    }
}

void VnDecoder::handleBridgeResetDescriptorPool(VnStreamReader& r) {
    uint64_t poolId = r.readU64();
    uint32_t flags = r.readU32();
    VkDescriptorPool pool = lookup(descriptorPools_, poolId);
    if (!pool) return;
    vkResetDescriptorPool(device_, pool, flags);
    // Erase all descriptor sets allocated from this pool
    for (auto it = descSetPool_.begin(); it != descSetPool_.end(); ) {
        if (it->second == poolId) {
            descriptorSets_.erase(it->first);
            it = descSetPool_.erase(it);
        } else {
            ++it;
        }
    }
}

void VnDecoder::handleBridgeFreeDescriptorSets(VnStreamReader& r) {
    uint64_t poolId = r.readU64();
    uint32_t count = r.readU32();
    if (count == 0) return;
    VkDescriptorPool pool = lookup(descriptorPools_, poolId);
    if (!pool) return;
    std::vector<uint64_t> setIds(count);
    std::vector<VkDescriptorSet> sets(count);
    for (uint32_t i = 0; i < count; i++) {
        setIds[i] = r.readU64();
        sets[i] = lookup(descriptorSets_, setIds[i]);
    }
    vkFreeDescriptorSets(device_, pool, count, sets.data());
    for (uint32_t i = 0; i < count; i++) {
        descriptorSets_.erase(setIds[i]);
        descSetPool_.erase(setIds[i]);
    }
}

void VnDecoder::flushPendingPresents() {
    for (auto& pp : pendingPresents_) {
        auto it = swapchains_.find(pp.scId);
        if (it == swapchains_.end()) continue;

        // Offscreen presentation has no vkQueuePresentKHR to consume the binary signal.
        if (pp.waitSemId && semPendingSignal_.erase(pp.waitSemId))
            flushPendingSubmits(lookup(semaphores_, pp.waitSemId), VK_NULL_HANDLE, VK_NULL_HANDLE);

        // No vkDeviceWaitIdle: render and readback are on the same queue.
        // The pipeline barrier inside readbackFrameAsync ensures render finishes
        // before the copy starts (ALL_COMMANDS_BIT → TRANSFER_BIT barrier).

        int curSlot = rbCur_;
        int prevSlot = 1 - rbCur_;

        uint32_t presentIdx = it->second.currentImageIndex;

        // Submit async readback to current slot (non-blocking).
        // GPU copies RT image → readback_[curSlot] staging buffer.
        const auto& sc = it->second;
        const bool direct = overlayPresent && presentIdx < sc.images.size() &&
            overlayPresent(pp.overlay, sc.images[presentIdx], sc.format, sc.extent);
        if (!noReadback_ && !direct) {
            readbackSubmitted_[curSlot] = readbackFrameAsync(presentIdx, it->second, curSlot);
        }

        // Offscreen source images remain independent of the presentation backend.
        // vkAcquireNextImageKHR
        // replaced with a simple ring rotation: next frame uses
        // (presentIdx + 1) % imageCount.

#if VBOXGPU_TIMING
        // Tag this readback slot with frame ID and present timestamp
        frameCounter_++;
        slotTiming_[curSlot].frameId = frameCounter_;
        slotTiming_[curSlot].presentUs = rtNowUs();
        RT_LOG(currentSeqId_, "P", "frame=%u present done", frameCounter_);
#endif

        lastPresentedImageIndex_ = presentIdx;

        // Internal ring rotate — replaces vkAcquireNextImageKHR.
        if (!it->second.images.empty()) {
            it->second.currentImageIndex =
                (presentIdx + 1) % (uint32_t)it->second.images.size();
        }

        // Method-A: defer only readback fence wait to after response send.
        rbReady_ = -1;
        // In interactive sessions start compressing this frame immediately
        // after the reply instead of waiting for the next Present.
        const int slot = lowLatency_ ? curSlot : prevSlot;
        deferredReadbackSlot_ = (readbackSubmitted_[slot] && !noReadback_) ? slot : -1;

        // Flip write slot for next frame
        rbCur_ = 1 - rbCur_;
    }
    pendingPresents_.clear();
}

void VnDecoder::completeReadback() {
    rbReady_ = -1; // a control-only batch must not publish the previous frame again
    if (deferredReadbackSlot_ < 0) return;
    int slot = deferredReadbackSlot_;
    deferredReadbackSlot_ = -1;

    // Bounded — readback fence never signaling shouldn't lock decoder thread.
    VkResult rbr = vkWaitForFences(device_, 1, &readbackFences_[slot], VK_TRUE, 2'000'000'000ull);
    if (rbr != VK_SUCCESS) {
        fprintf(stderr, "[Decoder] completeReadback: fence wait %d (slot=%d) — skipping this readback\n",
                (int)rbr, slot);
        recordVkError(rbr, "completeReadback fence wait");
        readbackSubmitted_[slot] = false;
        rbReady_ = -1;
        return;
    }
    readbackSubmitted_[slot] = false;
    // HOST_CACHED is independent of HOST_COHERENT. Invalidate only after
    // the transfer has completed, before the CPU copies pixels to the encoder.
    const auto& rb = readback_[slot];
    if (!rb.coherent) {
        VkMappedMemoryRange range{};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = rb.stagingMem;
        range.size = VK_WHOLE_SIZE;
        VkResult vr = vkInvalidateMappedMemoryRanges(device_, 1, &range);
        if (vr != VK_SUCCESS) {
            recordVkError(vr, "readback invalidate");
            return;
        }
    }
    rbReady_ = slot;
#if VBOXGPU_TIMING
    slotTiming_[slot].readbackUs = rtNowUs();
    readyFrameTiming_ = slotTiming_[slot];
    RT_LOG(currentSeqId_, "R", "frame=%u readback ready (deferred), age=%.2fms",
           readyFrameTiming_.frameId,
           (readyFrameTiming_.readbackUs - readyFrameTiming_.presentUs) / 1000.0);
#endif
}

void VnDecoder::flushPendingDestroys(bool drain) {
    if (pendingDestroys_.empty()) return;
    if(!drain)vkDeviceWaitIdle(device_);
    for (auto& fn : pendingDestroys_) fn();
    pendingDestroys_.clear();
}

HostSwapchain* VnDecoder::getSwapchain(uint64_t id) {
    auto it = swapchains_.find(id);
    return (it != swapchains_.end()) ? &it->second : nullptr;
}

void VnDecoder::cleanup() {
    fprintf(stderr, "[Decoder] cleanup() starting\n"); fflush(stderr);
    waitPendingWrites();
    shutdownWriteMemoryPool();
    releasePipelineCache();
    vkDeviceWaitIdle(device_);
    flushPendingDestroys(true);
    if (lastBatchFence_) vkDestroyFence(device_, lastBatchFence_, nullptr);
    lastBatchFence_ = VK_NULL_HANDLE;
    while (!submittedFences_.empty()) {
        vkDestroyFence(device_, submittedFences_.front(), nullptr);
        submittedFences_.pop();
    }
    // Cleanup per-CB fence pool
    for (auto& [id, f] : cbLastFence_) if (f) vkDestroyFence(device_, f, nullptr);
    cbLastFence_.clear();
    for (auto f : fencePool_) vkDestroyFence(device_, f, nullptr);
    fencePool_.clear();
    // Cleanup double-buffered frame readback resources
    for (int s = 0; s < 2; s++) {
        FrameReadback& rb = readback_[s];
        if (rb.mappedPtr) { vkUnmapMemory(device_, rb.stagingMem); rb.mappedPtr = nullptr; }
        if (rb.cmdBuf) vkFreeCommandBuffers(device_, rb.cmdPool, 1, &rb.cmdBuf);
        if (rb.cmdPool) vkDestroyCommandPool(device_, rb.cmdPool, nullptr);
        if (rb.stagingBuf) vkDestroyBuffer(device_, rb.stagingBuf, nullptr);
        if (rb.stagingMem) vkFreeMemory(device_, rb.stagingMem, nullptr);
        rb = {};
        if (readbackFences_[s]) vkDestroyFence(device_, readbackFences_[s], nullptr);
    }
    for (auto& entry : uploads_) {
        freeUpload(entry.second.current);
        for (auto& buf : entry.second.retired) freeUpload(buf);
    }
    uploads_.clear();

    if (acquireSemaphore_) vkDestroySemaphore(device_, acquireSemaphore_, nullptr);
    if (acquireFence_) vkDestroyFence(device_, acquireFence_, nullptr);
    for (auto& [id, p] : pipelines_) vkDestroyPipeline(device_, p, nullptr);
    for (auto& [id, l] : pipelineLayouts_) vkDestroyPipelineLayout(device_, l, nullptr);
    for (auto& [id, dsl] : descriptorSetLayouts_) vkDestroyDescriptorSetLayout(device_, dsl, nullptr);
    for (auto& [id, pool] : descriptorPools_) vkDestroyDescriptorPool(device_, pool, nullptr);
    descriptorSets_.clear();
    descSetPool_.clear();
    for (auto& [id, s] : samplers_) vkDestroySampler(device_, s, nullptr);
    // Collect swapchain image view handles to avoid double-destroy
    std::unordered_set<VkImageView> scViews;
    for (auto& [id, sc] : swapchains_)
        for (auto iv : sc.imageViews) scViews.insert(iv);
    for (auto& [id, iv] : imageViews_)
        if (scViews.find(iv) == scViews.end()) vkDestroyImageView(device_, iv, nullptr);
    for (auto& [id, img] : images_) {
        if ((id & 0xFFF00000ull) == 0xFFF00000ull) continue; // swapchain images — owned by swapchain
        vkDestroyImage(device_, img, nullptr);
    }
    externalOwners.clear();
    freshImages.clear();
    // A guest can disconnect without sending DestroyBuffer for every handle.
    for (auto& [id, buffer] : buffers_) vkDestroyBuffer(device_, buffer, nullptr);
    buffers_.clear();
    // Unmap all persistently mapped memories before freeing them.
    for (auto& [id, ptr] : persistentMaps_) {
        auto it = deviceMemories_.find(id);
        if (it != deviceMemories_.end())
            vkUnmapMemory(device_, it->second);
    }
    persistentMaps_.clear();
    for (auto& [id, mem] : deviceMemories_) vkFreeMemory(device_, mem, nullptr);
    for (auto& [id, m] : shaderModules_) vkDestroyShaderModule(device_, m, nullptr);
    for (auto& [id, fb] : framebuffers_) vkDestroyFramebuffer(device_, fb, nullptr);
    for (auto& [id, rp] : renderPasses_) vkDestroyRenderPass(device_, rp, nullptr);
    for (auto& [id, pool] : commandPools_) vkDestroyCommandPool(device_, pool, nullptr);
    for (auto& [id, sem] : semaphores_) vkDestroySemaphore(device_, sem, nullptr);
    for (auto& [id, f] : fences_) vkDestroyFence(device_, f, nullptr);
    for (auto& [id, sc] : swapchains_) {
        for (auto iv : sc.imageViews) if (iv) vkDestroyImageView(device_, iv, nullptr);
        for (auto im : sc.images)     if (im) vkDestroyImage(device_, im, nullptr);
        for (auto m  : sc.imageMems)  if (m)  vkFreeMemory(device_, m, nullptr);
    }
}

void VnDecoder::debugCaptureImage(VkImage img, VkFormat fmt, uint32_t w, uint32_t h,
                                   VkImageLayout currentLayout, const char* path) {
    if (!img || commandPools_.empty()) return;

    // Compute bytes per pixel from format for correct buffer sizing
    uint32_t bytesPerPixel = 4; // default R8G8B8A8
    if (fmt == VK_FORMAT_R16G16B16A16_SFLOAT) bytesPerPixel = 8;
    else if (fmt == VK_FORMAT_R32G32B32A32_SFLOAT) bytesPerPixel = 16;
    else if (fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB) bytesPerPixel = 4;
    VkDeviceSize bufSize = VkDeviceSize(w) * h * bytesPerPixel;
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;

    VkBufferCreateInfo bufInfo{};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = bufSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device_, &bufInfo, nullptr, &stagingBuf) != VK_SUCCESS) return;

    VkMemoryRequirements memReq;
    vkGetBufferMemoryRequirements(device_, stagingBuf, &memReq);

    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(physDevice_, &memProps);
    uint32_t memType = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((memReq.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            memType = i; break;
        }
    }
    if (memType == UINT32_MAX) { vkDestroyBuffer(device_, stagingBuf, nullptr); return; }

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = memType;
    if (vkAllocateMemory(device_, &allocInfo, nullptr, &stagingMem) != VK_SUCCESS) {
        vkDestroyBuffer(device_, stagingBuf, nullptr); return;
    }
    vkBindBufferMemory(device_, stagingBuf, stagingMem, 0);

    VkCommandBufferAllocateInfo cbAlloc{};
    cbAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbAlloc.commandPool = commandPools_.begin()->second;
    cbAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAlloc.commandBufferCount = 1;
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(device_, &cbAlloc, &cb);

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &beginInfo);

    VkImageMemoryBarrier imgBarrier{};
    imgBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    imgBarrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                              | VK_ACCESS_SHADER_WRITE_BIT;
    imgBarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    imgBarrier.oldLayout = currentLayout;
    imgBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    imgBarrier.image = img;
    imgBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &imgBarrier);

    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stagingBuf, 1, &copy);

    // Restore image to original layout so subsequent barriers remain valid
    if (currentLayout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        VkImageMemoryBarrier restoreBarrier{};
        restoreBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        restoreBarrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        restoreBarrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
        restoreBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        restoreBarrier.newLayout = currentLayout;
        restoreBarrier.image = img;
        restoreBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &restoreBarrier);
    }

    vkEndCommandBuffer(cb);

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cb;
    vkQueueSubmit(graphicsQueue_, 1, &submit, VK_NULL_HANDLE);
    vkQueueWaitIdle(graphicsQueue_);
    vkFreeCommandBuffers(device_, cbAlloc.commandPool, 1, &cb);

    void* mapped = nullptr;
    vkMapMemory(device_, stagingMem, 0, bufSize, 0, &mapped);
    if (mapped) {
        auto* px = static_cast<uint8_t*>(mapped);
        uint32_t stride = bytesPerPixel;
        uint32_t cOff = (h/2 * w + w/2) * stride;
        fprintf(stderr, "[DebugCap] %s bpp=%u: px0=(%u,%u,%u,%u) center=(%u,%u,%u,%u)\n",
                path, bytesPerPixel,
                px[0], px[1], px[2], px[3],
                px[cOff], px[cOff+1], px[cOff+2], px[cOff+3]);

        uint32_t rowStride = (w * 4 + 3u) & ~3u;
        uint32_t pixelDataSize = rowStride * h;
        uint32_t fileSize = 14 + 40 + pixelDataSize;
        FILE* f = fopen(path, "wb");
        if (f) {
            uint8_t fh[14] = {};
            fh[0]='B'; fh[1]='M';
            *(uint32_t*)(fh+2) = fileSize;
            *(uint32_t*)(fh+10) = 54;
            fwrite(fh, 1, 14, f);
            uint8_t dh[40] = {};
            *(uint32_t*)(dh+0) = 40;
            *(int32_t*)(dh+4) = w;
            *(int32_t*)(dh+8) = -(int32_t)h;
            *(uint16_t*)(dh+12) = 1;
            *(uint16_t*)(dh+14) = 32;
            *(uint32_t*)(dh+20) = pixelDataSize;
            fwrite(dh, 1, 40, f);
            uint8_t pad[4] = {};
            uint32_t padSize = rowStride - w*4;
            for (uint32_t y = 0; y < h; y++) {
                fwrite(px + y*w*4, 1, w*4, f);
                if (padSize) fwrite(pad, 1, padSize, f);
            }
            fclose(f);
        } else {
            fprintf(stderr, "[DebugCap] Failed to open %s for writing\n", path);
        }
        vkUnmapMemory(device_, stagingMem);
    } else {
        fprintf(stderr, "[DebugCap] vkMapMemory failed for %s\n", path);
    }

    vkDestroyBuffer(device_, stagingBuf, nullptr);
    vkFreeMemory(device_, stagingMem, nullptr);
}

bool VnDecoder::captureScreenshot(const char* path) {
    HostSwapchain* sc = getFirstSwapchain();
    if (!sc || sc->images.empty()) return false;

    uint32_t w = sc->extent.width;
    uint32_t h = sc->extent.height;

    // Prefer the readback buffer: it was captured BEFORE vkQueuePresentKHR, so the
    // contents are well-defined.  After present, the Vulkan spec says swapchain image
    // contents are undefined, which is why direct swapchain copies return black pixels.
    if (rbReady_ >= 0 && readback_[rbReady_].mappedPtr &&
        readback_[rbReady_].width == w && readback_[rbReady_].height == h) {
        fprintf(stderr, "[Screenshot] Using readback slot %d (frame %u, %ux%u)\n",
                rbReady_, readyFrameTiming_.frameId, w, h);
        const uint8_t* src = static_cast<const uint8_t*>(readback_[rbReady_].mappedPtr);
        // Invalidate host cache so CPU sees GPU writes
        VkMappedMemoryRange inv{};
        inv.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        inv.memory = readback_[rbReady_].stagingMem;
        inv.offset = 0;
        inv.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(device_, 1, &inv);

        // Inspect a few pixels
        auto px = [&](uint32_t x, uint32_t y) {
            const uint8_t* p = src + (y * w + x) * 4;
            fprintf(stderr, "[Screenshot] Pixel(%u,%u) BGRA=(%u,%u,%u,%u)\n",
                    x, y, p[0], p[1], p[2], p[3]);
        };
        px(w/2, h/2); px(0, 0); px(w/4, h/4);

        uint32_t rowStride = (w * 4 + 3u) & ~3u;
        uint32_t pixelDataSize = rowStride * h;
        uint32_t fileSize = 14 + 40 + pixelDataSize;
        FILE* f = fopen(path, "wb");
        if (!f) return false;
        uint8_t fh[14] = {};
        fh[0] = 'B'; fh[1] = 'M';
        *(uint32_t*)(fh + 2) = fileSize;
        *(uint32_t*)(fh + 10) = 14 + 40;
        fwrite(fh, 1, 14, f);
        uint8_t ih[40] = {};
        *(uint32_t*)(ih + 0) = 40; *(int32_t*)(ih + 4) = (int32_t)w;
        *(int32_t*)(ih + 8) = -(int32_t)h;  // negative = top-down
        *(uint16_t*)(ih + 12) = 1; *(uint16_t*)(ih + 14) = 32;
        *(uint32_t*)(ih + 16) = 0; *(uint32_t*)(ih + 20) = pixelDataSize;
        fwrite(ih, 1, 40, f);
        std::vector<uint8_t> row(rowStride, 0);
        for (uint32_t y = 0; y < h; y++) {
            memcpy(row.data(), src + y * w * 4, w * 4);
            fwrite(row.data(), 1, rowStride, f);
        }
        fclose(f);
        fprintf(stderr, "[Screenshot] Saved %s (%ux%u) from readback\n", path, w, h);
        return true;
    }

    // Fallback: copy directly from swapchain image.
    // NOTE: After vkQueuePresentKHR the image contents are undefined per Vulkan spec;
    // this path may return black on some drivers (see readback path above).
    uint32_t imgIdx = lastPresentedImageIndex_ < sc->images.size() ? lastPresentedImageIndex_ : 0;
    VkImage srcImage = sc->images[imgIdx];
    fprintf(stderr, "[Screenshot] Capturing swapchain image %u (current=%u, lastPresented=%u)\n",
            imgIdx, sc->currentImageIndex, lastPresentedImageIndex_);

    // Create host-visible buffer for the copy
    VkDeviceSize bufferSize = VkDeviceSize(w) * h * 4; // BGRA8
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;

    VkBufferCreateInfo bufInfo{};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = bufferSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device_, &bufInfo, nullptr, &stagingBuf) != VK_SUCCESS) return false;

    VkMemoryRequirements memReq;
    vkGetBufferMemoryRequirements(device_, stagingBuf, &memReq);

    // Find HOST_VISIBLE memory type
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(physDevice_, &memProps);
    uint32_t memType = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((memReq.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            memType = i;
            break;
        }
    }
    if (memType == UINT32_MAX) {
        vkDestroyBuffer(device_, stagingBuf, nullptr);
        return false;
    }

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = memType;
    if (vkAllocateMemory(device_, &allocInfo, nullptr, &stagingMem) != VK_SUCCESS) {
        vkDestroyBuffer(device_, stagingBuf, nullptr);
        return false;
    }
    vkBindBufferMemory(device_, stagingBuf, stagingMem, 0);

    // Use a one-shot command buffer to copy
    VkCommandBufferAllocateInfo cbAlloc{};
    cbAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbAlloc.commandPool = commandPools_.begin()->second;
    cbAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAlloc.commandBufferCount = 1;
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(device_, &cbAlloc, &cb);

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &beginInfo);

    // Transition image to TRANSFER_SRC
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.image = srcImage;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    // Copy image to buffer
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cb, srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           stagingBuf, 1, &copy);

    // Transition back to PRESENT_SRC
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    vkEndCommandBuffer(cb);

    // Wait for the graphics queue to be idle before submitting the copy CB.
    // Same-queue ordering ensures render finishes before copy starts.
    VkResult waitIdleRes = vkQueueWaitIdle(graphicsQueue_);
    if (waitIdleRes != VK_SUCCESS)
        fprintf(stderr, "[Screenshot] vkQueueWaitIdle returned %d (device lost?)\n", (int)waitIdleRes);

    VkFence copyFence = VK_NULL_HANDLE;
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    vkCreateFence(device_, &fci, nullptr, &copyFence);

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cb;
    VkResult submitRes = vkQueueSubmit(graphicsQueue_, 1, &submit, copyFence);
    VkResult waitRes = vkWaitForFences(device_, 1, &copyFence, VK_TRUE, 5000000000ull); // 5s timeout
    fprintf(stderr, "[Screenshot] copy submit=%d waitFence=%d\n", (int)submitRes, (int)waitRes);
    vkDestroyFence(device_, copyFence, nullptr);

    vkFreeCommandBuffers(device_, cbAlloc.commandPool, 1, &cb);

    // Map first, then invalidate cache (required for non-HOST_COHERENT memory)
    void* data = nullptr;
    vkMapMemory(device_, stagingMem, 0, bufferSize, 0, &data);
    if (!data) {
        vkDestroyBuffer(device_, stagingBuf, nullptr);
        vkFreeMemory(device_, stagingMem, nullptr);
        return false;
    }
    VkMappedMemoryRange flushRange{};
    flushRange.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    flushRange.memory = stagingMem;
    flushRange.offset = 0;
    flushRange.size = VK_WHOLE_SIZE;
    vkInvalidateMappedMemoryRanges(device_, 1, &flushRange);

    // BMP: row padding to 4-byte boundary
    uint32_t rowStride = (w * 4 + 3u) & ~3u;
    uint32_t pixelDataSize = rowStride * h;
    uint32_t fileSize = 14 + 40 + pixelDataSize;

    FILE* f = fopen(path, "wb");
    if (!f) {
        vkUnmapMemory(device_, stagingMem);
        vkDestroyBuffer(device_, stagingBuf, nullptr);
        vkFreeMemory(device_, stagingMem, nullptr);
        return false;
    }

    // BMP file header (14 bytes)
    uint8_t fh[14] = {};
    fh[0] = 'B'; fh[1] = 'M';
    *(uint32_t*)(fh + 2) = fileSize;
    *(uint32_t*)(fh + 10) = 14 + 40; // pixel data offset
    fwrite(fh, 1, 14, f);

    // DIB header (40 bytes, BITMAPINFOHEADER)
    uint8_t dh[40] = {};
    *(uint32_t*)(dh + 0) = 40;
    *(int32_t*)(dh + 4) = w;
    *(int32_t*)(dh + 8) = -(int32_t)h; // negative = top-down
    *(uint16_t*)(dh + 12) = 1;  // planes
    *(uint16_t*)(dh + 14) = 32; // bits per pixel (BGRA)
    *(uint32_t*)(dh + 20) = pixelDataSize;
    fwrite(dh, 1, 40, f);

    // Write pixel rows (already BGRA from Vulkan B8G8R8A8)
    auto* pixels = static_cast<uint8_t*>(data);
    uint8_t pad[4] = {};
    uint32_t padSize = rowStride - w * 4;
    for (uint32_t y = 0; y < h; y++) {
        fwrite(pixels + y * w * 4, 1, w * 4, f);
        if (padSize) fwrite(pad, 1, padSize, f);
    }

    fclose(f);
    vkUnmapMemory(device_, stagingMem);
    vkDestroyBuffer(device_, stagingBuf, nullptr);
    vkFreeMemory(device_, stagingMem, nullptr);

    // Log center pixel for quick black-screen diagnosis
    {
        auto* px = static_cast<uint8_t*>(data);
        uint32_t cx = w / 2, cy = h / 2;
        uint32_t off = (cy * w + cx) * 4;
        fprintf(stderr, "[Screenshot] Center pixel BGRA=(%u,%u,%u,%u)\n",
                px[off], px[off+1], px[off+2], px[off+3]);
        // Also log a few pixels from top-left and middle
        fprintf(stderr, "[Screenshot] TopLeft BGRA=(%u,%u,%u,%u)  Mid1 BGRA=(%u,%u,%u,%u)\n",
                px[0], px[1], px[2], px[3],
                px[(cy/2 * w + w/2) * 4], px[(cy/2 * w + w/2) * 4 + 1],
                px[(cy/2 * w + w/2) * 4 + 2], px[(cy/2 * w + w/2) * 4 + 3]);
    }
    fprintf(stderr, "[Screenshot] Saved %s (%ux%u)\n", path, w, h);

    // DEBUG: capture internal RTs to diagnose black swapchain output.
    // img=261 is the final LDR RT before the swapchain blit; img=265 is upstream.
    // If 261 is non-black but swapchain is black → blit broken.
    // If 261 is black too → rendering chain broken upstream.
    {
        static int dbgCap = 0;
        if (dbgCap < 3) {
            auto captureRT = [&](uint64_t imgId, VkFormat fmt, uint32_t rw, uint32_t rh, const char* tag) {
                auto it = images_.find(imgId);
                if (it == images_.end()) return;
                char p[256];
                snprintf(p, sizeof(p), "S:/bld/vboxgpu/dbg_%s_%d.bmp", tag, dbgCap);
                auto li = imageLayouts_.find(imgId);
                VkImageLayout lay = (li != imageLayouts_.end()) ? li->second : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                fprintf(stderr, "[DbgCap] img=%llu trackedLayout=%d -> %s\n",
                        (unsigned long long)imgId, (int)lay, p);
                debugCaptureImage(it->second, fmt, rw, rh, lay, p);
            };
            // uk_livetest.bin RTs (800x600 recording):
            // img=271: HDR color RT (fmt=91/R16G16B16A16_SFLOAT, 800x600)
            // img=268: LDR color RT (fmt=37/R8G8B8A8_UNORM, 800x600)
            // img=259: another LDR RT (fmt=37, 800x600)
            captureRT(271, VK_FORMAT_R16G16B16A16_SFLOAT, 800, 600, "rt271_hdr");
            captureRT(268, VK_FORMAT_R8G8B8A8_UNORM, 800, 600, "rt268_ldr");
            captureRT(259, VK_FORMAT_R8G8B8A8_UNORM, 800, 600, "rt259_ldr");
            dbgCap++;
        }
    }

    return true;
}

// --- Frame readback for TCP return ---

void VnDecoder::ensureReadbackResources(int slot, uint32_t w, uint32_t h) {
    FrameReadback& rb = readback_[slot];
    VkDeviceSize needed = VkDeviceSize(w) * h * 4; // BGRA8
    if (rb.stagingBuf && rb.bufferSize >= needed) {
        rb.width = w;
        rb.height = h;
        return;
    }

    // Cleanup old resources
    if (rb.mappedPtr) {
        vkUnmapMemory(device_, rb.stagingMem);
        rb.mappedPtr = nullptr;
    }
    if (rb.cmdBuf) {
        vkFreeCommandBuffers(device_, rb.cmdPool, 1, &rb.cmdBuf);
        rb.cmdBuf = VK_NULL_HANDLE;
    }
    if (rb.cmdPool) {
        vkDestroyCommandPool(device_, rb.cmdPool, nullptr);
        rb.cmdPool = VK_NULL_HANDLE;
    }
    if (rb.stagingBuf) {
        vkDestroyBuffer(device_, rb.stagingBuf, nullptr);
        rb.stagingBuf = VK_NULL_HANDLE;
    }
    if (rb.stagingMem) {
        vkFreeMemory(device_, rb.stagingMem, nullptr);
        rb.stagingMem = VK_NULL_HANDLE;
    }

    // Create dedicated command pool + buffer (resettable)
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = graphicsFamily_;
    if (vkCreateCommandPool(device_, &poolInfo, nullptr, &rb.cmdPool) != VK_SUCCESS) {
        fprintf(stderr, "[Readback] slot%d: Failed to create command pool\n", slot);
        return;
    }

    VkCommandBufferAllocateInfo cbAlloc{};
    cbAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbAlloc.commandPool = rb.cmdPool;
    cbAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAlloc.commandBufferCount = 1;
    vkAllocateCommandBuffers(device_, &cbAlloc, &rb.cmdBuf);

    // Create staging buffer
    VkBufferCreateInfo bufInfo{};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = needed;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device_, &bufInfo, nullptr, &rb.stagingBuf) != VK_SUCCESS) {
        fprintf(stderr, "[Readback] slot%d: Failed to create staging buffer\n", slot);
        return;
    }

    VkMemoryRequirements memReq;
    vkGetBufferMemoryRequirements(device_, rb.stagingBuf, &memReq);

    // Prefer HOST_VISIBLE + HOST_CACHED for fast CPU reads
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(physDevice_, &memProps);
    uint32_t memType = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((memReq.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags &
             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) ==
             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) {
            memType = i;
            break;
        }
    }
    if (memType == UINT32_MAX) {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if ((memReq.memoryTypeBits & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                memType = i;
                break;
            }
        }
    }
    if (memType == UINT32_MAX) {
        fprintf(stderr, "[Readback] slot%d: No suitable memory type\n", slot);
        vkDestroyBuffer(device_, rb.stagingBuf, nullptr);
        rb.stagingBuf = VK_NULL_HANDLE;
        return;
    }

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = memType;
    if (vkAllocateMemory(device_, &allocInfo, nullptr, &rb.stagingMem) != VK_SUCCESS) {
        vkDestroyBuffer(device_, rb.stagingBuf, nullptr);
        rb.stagingBuf = VK_NULL_HANDLE;
        return;
    }
    // Map the entire allocation so VK_WHOLE_SIZE includes any atom padding.
    rb.coherent = (memProps.memoryTypes[memType].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    VkResult vr = vkBindBufferMemory(device_, rb.stagingBuf, rb.stagingMem, 0);
    if (vr == VK_SUCCESS)
        vr = vkMapMemory(device_, rb.stagingMem, 0, VK_WHOLE_SIZE, 0, &rb.mappedPtr);
    if (vr != VK_SUCCESS) {
        recordVkError(vr, "readback bind/map");
        vkDestroyBuffer(device_, rb.stagingBuf, nullptr);
        vkFreeMemory(device_, rb.stagingMem, nullptr);
        rb.stagingBuf = VK_NULL_HANDLE;
        rb.stagingMem = VK_NULL_HANDLE;
        rb.mappedPtr = nullptr;
        return;
    }

    rb.width = w;
    rb.height = h;
    rb.bufferSize = needed;
    fprintf(stderr, "[Readback] slot%d: Allocated %ux%u staging buffer (%llu bytes)\n",
            slot, w, h, (unsigned long long)needed);
}

// Submit an async readback copy of the swapchain image into readback_[slot].
// The live session waits on the selected fence after sending the reply.
bool VnDecoder::readbackFrameAsync(uint32_t imageIndex, HostSwapchain& sc, int slot) {
    ensureReadbackResources(slot, sc.extent.width, sc.extent.height);
    FrameReadback& rb = readback_[slot];
    if (!rb.stagingBuf || !rb.mappedPtr) return false;

    VkImage srcImage = sc.images[imageIndex];

    vkResetCommandBuffer(rb.cmdBuf, 0);

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(rb.cmdBuf, &beginInfo);

    // Transition swapchain image: PRESENT_SRC → TRANSFER_SRC
    // srcStage = ALL_COMMANDS ensures render work on same queue is complete first.
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.image = srcImage;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(rb.cmdBuf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    // Copy image to staging buffer
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {sc.extent.width, sc.extent.height, 1};
    vkCmdCopyImageToBuffer(rb.cmdBuf, srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           rb.stagingBuf, 1, &copy);

    // Transition back: TRANSFER_SRC → PRESENT_SRC
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkMemoryBarrier hostRead{};
    hostRead.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    hostRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    hostRead.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(rb.cmdBuf, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &hostRead, 0, nullptr, 1, &barrier);

    vkEndCommandBuffer(rb.cmdBuf);

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &rb.cmdBuf;

    VkResult vr = vkResetFences(device_, 1, &readbackFences_[slot]);
    if (vr == VK_SUCCESS)
        vr = vkQueueSubmit(graphicsQueue_, 1, &submit, readbackFences_[slot]);
    if (vr != VK_SUCCESS) recordVkError(vr, "readback submit");
    return vr == VK_SUCCESS;
}
