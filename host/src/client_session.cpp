#include "client_session.h"
#include "host_overlay.h"
#include "video_session.h"
#include <lz4.h>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
#include <cstdio>
#include <cstring>
#include <chrono>
#include <ctime>


#include "../../common/timing.h"

// TCP helpers — reuse the static inline functions from tcp_transport.h
// (already included via the header chain)

ClientSession::ClientSession(int id, VkPhysicalDevice physDevice, VkInstance instance,
                             HINSTANCE hInstance)
    : id_(id), physDevice_(physDevice), instance_(instance), hInstance_(hInstance) {}

ClientSession::~ClientSession() {
    join();
    destroySessionWindow();
}

void ClientSession::createSessionWindow() {
    char className[64];
    snprintf(className, sizeof(className), "VBoxGPUSession%d", id_);

    WNDCLASSEXA wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = hInstance_;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = className;
    RegisterClassExA(&wc);

    char title[128];
    snprintf(title, sizeof(title), "VBox GPU Bridge - Client %d", id_);

    RECT rect = { 0, 0, 800, 600 };
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    // Use normal window style for replay (WGC can't capture WS_EX_TOOLWINDOW)
    DWORD exStyle = replay_ ? 0 : WS_EX_TOOLWINDOW;
    hwnd_ = CreateWindowExA(exStyle, className, title,
                            WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                            rect.right - rect.left, rect.bottom - rect.top,
                            nullptr, nullptr, hInstance_, nullptr);
    if (replay_ || !getenv("VBOXGPU_OVERLAY_VM")) ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);
    // Ensure not cloaked by default
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute(hwnd_, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
}

void ClientSession::destroySessionWindow() {
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void ClientSession::start(SOCKET clientSock, const char* dumpDir) {
    clientSock_ = clientSock;
    if (dumpDir) {
        char path[512];
        snprintf(path, sizeof(path), "%s\\session_%d.bin", dumpDir, id_);
        dumpFile_ = fopen(path, "wb");
        if (dumpFile_)
            fprintf(stderr, "[Session %d] Recording to %s\n", id_, path);
    }
    const char* latency = getenv("VBOXGPU_LOW_LATENCY");
    decoder_.lowLatency_ = latency && strcmp(latency, "1") == 0;
    if (decoder_.lowLatency_)
        fprintf(stderr, "[Session %d] Low latency: current readback, LZ4 acceleration 4\n", id_);
    replay_ = false;
    running_ = true;
    compRunning_ = true;
    compressThread_ = std::thread(&ClientSession::compressLoop, this);
    workerThread_ = std::thread(&ClientSession::workerLoop, this);
    fprintf(stderr, "[Session %d] Started (live%s)\n", id_, dumpFile_ ? ", recording" : "");
}

void ClientSession::startReplay(std::vector<ReplayBatch> batches, const char* saveFramesDir) {
    replay_ = true;
    replayBatches_ = std::move(batches);
    saveFramesDir_ = saveFramesDir;
    running_ = true;
    compRunning_ = true;
    compressThread_ = std::thread(&ClientSession::compressLoop, this);
    workerThread_ = std::thread(&ClientSession::replayLoop, this);
    fprintf(stderr, "[Session %d] Started (replay, %zu batches)\n", id_, replayBatches_.size());
}

void ClientSession::join() {
    if (workerThread_.joinable()) workerThread_.join();
    compRunning_ = false;
    cjCV_.notify_all();
    if (compressThread_.joinable()) compressThread_.join();
}

void ClientSession::compressLoop() {
    // Exchange owned buffers under the existing locks. Keep the output
    // allocation at its high water mark; only compSize bytes go on the wire.
    std::vector<uint8_t> localRaw, compressed;
    const int acceleration = decoder_.lowLatency_ ? 4 : 1;
    while (compRunning_) {
        std::unique_lock<std::mutex> lock(cjMutex_);
        cjCV_.wait(lock, [&] { return compJob_.valid || !compRunning_; });
        if (!compRunning_) break;

        uint32_t w = compJob_.w, h = compJob_.h;
        uint32_t jobFrameId = compJob_.frameId;
        uint64_t jobPresentUs = compJob_.presentUs;
        uint64_t jobReadbackUs = compJob_.readbackUs;
        localRaw.swap(compJob_.rawData);
        compJob_.valid = false;
        lock.unlock();

        uint32_t rawSize = static_cast<uint32_t>(localRaw.size());
        int bound = LZ4_compressBound(rawSize);
        if (compressed.size() < static_cast<size_t>(bound)) compressed.resize(bound);
        int csz = LZ4_compress_fast(
            reinterpret_cast<const char*>(localRaw.data()),
            reinterpret_cast<char*>(compressed.data()),
            rawSize, bound, acceleration);

        if (csz > 0) {
            std::lock_guard<std::mutex> rlock(crMutex_);
            compResult_.compData.swap(compressed);
            compResult_.w             = w;
            compResult_.h             = h;
            compResult_.rawSize       = rawSize;
            compResult_.compSize      = static_cast<uint32_t>(csz);
            compResult_.valid         = true;
            compResult_.frameId       = jobFrameId;
            compResult_.presentUs     = jobPresentUs;
            compResult_.readbackUs    = jobReadbackUs;
            compResult_.compressDoneUs = rtNowUs();
        }
    }
}

// Both Start/Stop are called from the dashboard window thread. They MUST NOT
// touch dbgRecordFile_ directly — that's worker-thread-owned. They only flip
// the atomic flag; the worker observes it on the next batch and does the
// open/close itself.
void ClientSession::startRecording() {
    dbgRecordRequested_.store(true, std::memory_order_release);
}

void ClientSession::stopRecording() {
    dbgRecordRequested_.store(false, std::memory_order_release);
}

void ClientSession::workerLoop() {
    // Create window + Vulkan on worker thread (so DestroyWindow works on exit)
    createSessionWindow();
    vk_.instance = instance_;
    vk_.physicalDevice = physDevice_;
    createSurface(vk_, hwnd_, hInstance_);
    createLogicalDevice(vk_);
    decoder_.init(vk_.physicalDevice, vk_.device, vk_.graphicsQueue,
                  vk_.graphicsFamily, vk_.surface);
    decoder_.setHwnd(hwnd_);
    bool disableReadback = (getenv("VBOXGPU_NO_READBACK") != nullptr);
    decoder_.noReadback_ = disableReadback;
    HostOverlay overlay(vk_);
    const char* vm = getenv("VBOXGPU_OVERLAY_VM");
    if (vm && !disableReadback && getenv("VBOXGPU_LOOPBACK_ONLY") &&
        overlay.start(reinterpret_cast<HWND>(strtoull(vm, nullptr, 10)))) {
        decoder_.overlayPresent = [&overlay](const bridge::OverlayFrame& frame, VkImage src,
                                             VkFormat fmt, VkExtent2D size) {
            return overlay.present(frame, src, fmt, size);
        };
    }

    constexpr size_t BUF_SIZE = bridge::maxBatchBytes;
    std::vector<uint8_t> recvBuf(BUF_SIZE);
    std::vector<uint8_t> sendBuf;

    std::vector<uint8_t> packed;
    BulkChannel bulk;
    bool negotiated = false,videoEnabled=false;
    VideoSession video(vk_,decoder_);
    int fpsFrameCount = 0;
    auto fpsLastTime = std::chrono::steady_clock::now();

    CompressResult result;
    while (running_) {
        // Receive
        size_t bytesRead = 0;
        if (!bulk.recv(clientSock_, recvBuf.data(), recvBuf.size(), bytesRead)) {
            fprintf(stderr, "[Session %d] Client disconnected.\n", id_);
            break;
        }
        if(videoEnabled && bytesRead>8 && !memcmp(recvBuf.data(),&vdv::packedBatch,4)){
            uint32_t raw=0;
            memcpy(&raw,recvBuf.data()+4,4);
            if(raw>recvBuf.size() || raw<=bytesRead || bytesRead>(40u<<20))break;
            packed.assign(recvBuf.begin()+8,recvBuf.begin()+bytesRead);
            if(LZ4_decompress_safe(reinterpret_cast<const char*>(packed.data()),
                 reinterpret_cast<char*>(recvBuf.data()),int(packed.size()),int(raw))!=int(raw))break;
            bytesRead=raw;
        }
        const auto frameLen = bytesRead;
        if (frameLen == 4 && !memcmp(recvBuf.data(), &BulkChannel::hello, 4)) {
            if (negotiated || !getenv("VBOXGPU_LOOPBACK_ONLY")) break;
            LARGE_INTEGER ticks;
            QueryPerformanceCounter(&ticks);
            uint64_t token = uint64_t(ticks.QuadPart) ^ (uint64_t(GetCurrentThreadId()) << 32);
            if (!bulk.open(token, true)) token = 0;
            fprintf(stderr, "[Session %d] bulk share %s\n", id_, token ? "ready" : "unavailable");
            if (!tcp_send_framed(clientSock_, reinterpret_cast<const uint8_t*>(&token), 8) || !token) break;
            negotiated = true;
            continue;
        }
        if (!negotiated && frameLen == sizeof(bridge::hello) &&
            (!memcmp(recvBuf.data(), &bridge::hello, 4) || !memcmp(recvBuf.data(), &vdv::hello, 4))) {
            videoEnabled=!memcmp(recvBuf.data(),&vdv::hello,4) && getenv("VBOXGPU_LOOPBACK_ONLY") && getenv("VBOXGPU_VIDEO");
            decoder_.scopedSwapImages = videoEnabled;
            VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            VkPhysicalDeviceProperties2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            info.pNext = &driver;
            vkGetPhysicalDeviceProperties2(physDevice_, &info);
            const auto& p = info.properties;
            bridge::Adapter a{videoEnabled?vdv::hello:bridge::hello, p.vendorID, p.deviceID, uint32_t(p.deviceType),
                              p.driverVersion, uint32_t(driver.driverID), p.apiVersion};
            memcpy(a.name, p.deviceName, sizeof(a.name));
            for (uint32_t i = 0; i < 7; ++i) {
                VkFormatProperties fp{};
                vkGetPhysicalDeviceFormatProperties(physDevice_, VkFormat(VK_FORMAT_D16_UNORM + i), &fp);
                a.depthFeatures[i][0] = fp.linearTilingFeatures;
                a.depthFeatures[i][1] = fp.optimalTilingFeatures;
                a.depthFeatures[i][2] = fp.bufferFeatures;
            }
            fprintf(stderr, "[Bridge] %s vendor=%04x device=%04x driver=%u\n",
                    a.name, a.vendor, a.device, a.driverId);
            if (!tcp_send_framed(clientSock_, reinterpret_cast<const uint8_t*>(&a), sizeof(a))) break;
            continue;
        }

        if(videoEnabled && frameLen>=sizeof(vdv::Header) && !memcmp(recvBuf.data(),&vdv::tag,4)) {
            vdv::Result result;
            try { result.status=video.run(recvBuf.data(),frameLen,result); }
            catch(const std::bad_alloc&) {result.status=E_OUTOFMEMORY;}
            if(FAILED(result.status))fprintf(stderr,"[Video] op=%u failed %08x len=%zu\n",recvBuf[8],unsigned(result.status),size_t(frameLen));
            if(!bulk.send(clientSock_,reinterpret_cast<const uint8_t*>(&result),sizeof(result)))break;
            continue;
        }

        // Pure query. Do not flush partially recorded CBs or consume a frame.
        if (frameLen == sizeof(bridge::ImageQuery) &&
            memcmp(recvBuf.data(), &bridge::queryImage, sizeof(bridge::queryImage)) == 0) {
            bridge::ImageQuery q;
            memcpy(&q, recvBuf.data(), sizeof(q));
            auto reply = decoder_.queryImage(q);
            if (!bulk.send(clientSock_, reinterpret_cast<const uint8_t*>(&reply), sizeof(reply))) break;
            continue;
        }

        // Record to dump file if enabled
        if (dumpFile_) {
            uint32_t sz = static_cast<uint32_t>(bytesRead);
            fwrite(&sz, sizeof(sz), 1, dumpFile_);
            fwrite(recvBuf.data(), 1, bytesRead, dumpFile_);
            fflush(dumpFile_);
        }
        // On-demand recording: react to flag transitions from dashboard thread.
        // Worker thread exclusively owns dbgRecordFile_ — no cross-thread races.
        bool wantRec = dbgRecordRequested_.load(std::memory_order_acquire);
        if (wantRec && !dbgRecordFile_) {
            CreateDirectoryA("S:\\bld\\vboxgpu\\recordings", nullptr); // ignore EXISTS
            char path[512];
            snprintf(path, sizeof(path),
                     "S:\\bld\\vboxgpu\\recordings\\rec_S%d_N%d_T%lld.bin",
                     id_, dbgRecordIdx_ + 1, (long long)time(nullptr));
            dbgRecordFile_ = fopen(path, "wb");
            if (dbgRecordFile_) {
                ++dbgRecordIdx_;
                dbgRecordBatchCount_ = 0;
                fprintf(stderr, "[Session %d] Record START: %s\n", id_, path);
            } else {
                fprintf(stderr, "[Session %d] Record START FAILED: %s (errno=%d)\n",
                        id_, path, errno);
                // Drop request to avoid retry storm; user can click Start again.
                dbgRecordRequested_.store(false, std::memory_order_release);
            }
        } else if (!wantRec && dbgRecordFile_) {
            fclose(dbgRecordFile_);
            dbgRecordFile_ = nullptr;
            fprintf(stderr, "[Session %d] Record STOP (%llu batches)\n", id_,
                    (unsigned long long)dbgRecordBatchCount_);
            dbgRecordBatchCount_ = 0;
        }
        if (dbgRecordFile_) {
            uint32_t sz = static_cast<uint32_t>(bytesRead);
            fwrite(&sz, sizeof(sz), 1, dbgRecordFile_);
            fwrite(recvBuf.data(), 1, bytesRead, dbgRecordFile_);
            fflush(dbgRecordFile_);
            dbgRecordBatchCount_++;
        }

#if VBOXGPU_TIMING
        decoder_.batchRecvUs_ = rtNowUs();
        RT_LOG(0, "T2", "recv %zu bytes", bytesRead);
#endif

        // Execute — Method-A pipeline: readback wait + acquire deferred to after send
        if (!decoder_.execute(recvBuf.data(), bytesRead)) {
            fprintf(stderr, "[Session %d] Command stream execution failed.\n", id_);
            break;
        }

        // Get compressed result (from previous iteration's compress job)
        result.valid = false;
        if (!disableReadback) {
            std::lock_guard<std::mutex> lock(crMutex_);
            if (compResult_.valid) {
                std::swap(result, compResult_);
            }
        }

        // Build response
        auto* sc = decoder_.getFirstSwapchain();
        uint32_t imageIndex = sc ? sc->currentImageIndex : 0;
        size_t payloadSize = 16;

        // FPS counter
        fpsFrameCount++;
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - fpsLastTime).count();
        if (elapsed >= 1000) {
            fprintf(stderr, "[Session %d] batches/s: %.1f\n", id_, fpsFrameCount * 1000.0 / elapsed);
            fpsFrameCount = 0;
            fpsLastTime = now;
        }

        size_t bdaBytes = 4 + decoder_.pendingBdaResults_.size() * 16;
        constexpr size_t TIMING_BYTES = 48;
        // (R5) Always-present trailer: 4-byte magic 'EROR' + 4-byte VkResult.
        // Sticky — once a fatal error is recorded the ICD trips device-lost on
        // next response without waiting for socket close. Magic disambiguates
        // from older host versions that don't write this trailer (the ICD
        // there'd otherwise read random tail bytes as an error code).
        constexpr size_t ERROR_BYTES = 8;

        if (result.valid) {
            uint32_t csz = result.compSize;
            if (sendBuf.size() < 16 + csz + bdaBytes + TIMING_BYTES + ERROR_BYTES)
                sendBuf.resize(16 + csz + bdaBytes + TIMING_BYTES + ERROR_BYTES);
            memcpy(sendBuf.data(),      &imageIndex,    4);
            memcpy(sendBuf.data() + 4,  &result.w,      4);
            memcpy(sendBuf.data() + 8,  &result.h,      4);
            memcpy(sendBuf.data() + 12, &csz,           4);
            memcpy(sendBuf.data() + 16, result.compData.data(), csz);
            payloadSize = 16 + csz;
        } else {
            if (sendBuf.size() < 16 + bdaBytes + TIMING_BYTES + ERROR_BYTES)
                sendBuf.resize(16 + bdaBytes + TIMING_BYTES + ERROR_BYTES);
            memset(sendBuf.data(), 0, 16);
            memcpy(sendBuf.data(), &imageIndex, 4);
            payloadSize = 16;
        }

        // Append BDA results
        uint32_t bdaCount = static_cast<uint32_t>(decoder_.pendingBdaResults_.size());
        memcpy(sendBuf.data() + payloadSize, &bdaCount, 4);
        for (uint32_t i = 0; i < bdaCount; i++) {
            memcpy(sendBuf.data() + payloadSize + 4 + i * 16,
                   &decoder_.pendingBdaResults_[i].bufferId, 8);
            memcpy(sendBuf.data() + payloadSize + 4 + i * 16 + 8,
                   &decoder_.pendingBdaResults_[i].address, 8);
        }
        payloadSize += 4 + bdaCount * 16;

#if VBOXGPU_TIMING
        uint64_t hostSendUs = rtNowUs();
        if (sendBuf.size() < payloadSize + TIMING_BYTES)
            sendBuf.resize(payloadSize + TIMING_BYTES);
        size_t tp = payloadSize;
        memcpy(sendBuf.data() + tp,      &decoder_.currentSeqId_, 4);
        memcpy(sendBuf.data() + tp + 4,  &decoder_.batchRecvUs_,  8);
        memcpy(sendBuf.data() + tp + 12, &hostSendUs,            8);
        uint32_t ftFrameId = result.valid ? result.frameId : 0;
        uint64_t ftPresentUs = result.valid ? result.presentUs : 0;
        uint64_t ftReadbackUs = result.valid ? result.readbackUs : 0;
        uint64_t ftCompressUs = result.valid ? result.compressDoneUs : 0;
        memcpy(sendBuf.data() + tp + 20, &ftFrameId,     4);
        memcpy(sendBuf.data() + tp + 24, &ftPresentUs,   8);
        memcpy(sendBuf.data() + tp + 32, &ftReadbackUs,  8);
        memcpy(sendBuf.data() + tp + 40, &ftCompressUs,  8);
        payloadSize += TIMING_BYTES;
        RT_LOG(decoder_.currentSeqId_, "T6", "send %zu bytes, host=%.2fms frame=%u",
               payloadSize, (hostSendUs - decoder_.batchRecvUs_) / 1000.0, ftFrameId);
#endif

        // A recoverable allocation error must never poison the sticky fatal trailer.
        if (decoder_.allocation_.magic == bridge::alloc) {
            size_t end = payloadSize + sizeof(bridge::Allocation);
            if (sendBuf.size() < end) sendBuf.resize(end);
            memcpy(sendBuf.data() + payloadSize, &decoder_.allocation_, sizeof(bridge::Allocation));
            payloadSize = end;
        }
        // (R5) Append [magic 'EROR'(4)][errCode(4)] trailer. Sticky.
        {
            int32_t errCode = decoder_.getFirstVkError();
            const uint32_t magic = 0x524F5245u; // 'EROR' little-endian
            if (sendBuf.size() < payloadSize + ERROR_BYTES)
                sendBuf.resize(payloadSize + ERROR_BYTES);
            memcpy(sendBuf.data() + payloadSize,     &magic,   4);
            memcpy(sendBuf.data() + payloadSize + 4, &errCode, 4);
            payloadSize += ERROR_BYTES;
        }

        // Send framed response — do this BEFORE readback wait (Method-A pipeline)
        // Bulk slots require one response per request. Prefix the ordinary
        // reply with length-delimited downloads from this submission only.
        size_t prefix=0;
        for (const auto& pkt : decoder_.downloadPackets) prefix+=sizeof(uint32_t)*2+pkt.size();
        if (prefix) {
            if (prefix+payloadSize > ((videoEnabled?32u:16u)<<20)) {
                fprintf(stderr,"[Download] reply exceeds guest receive limit\n");
                break;
            }
            if (sendBuf.size()<payloadSize+prefix) sendBuf.resize(payloadSize+prefix);
            memmove(sendBuf.data()+prefix,sendBuf.data(),payloadSize);
            size_t pos=0;
            for (const auto& pkt : decoder_.downloadPackets) {
                uint32_t len=uint32_t(pkt.size());
                memcpy(sendBuf.data()+pos,&BridgeDownload::tag,4);
                memcpy(sendBuf.data()+pos+4,&len,4);
                memcpy(sendBuf.data()+pos+8,pkt.data(),len);
                pos+=8+len;
            }
            payloadSize+=prefix;
        }
        if (!bulk.send(clientSock_, sendBuf.data(), payloadSize)) {
            fprintf(stderr, "[Session %d] Send failed.\n", id_);
            break;
        }

        // --- Method-A: deferred work after response sent ---
        // While guest processes the response and encodes the next batch,
        // we complete the readback (fence wait), post compress job, and acquire.
        // This overlaps GPU readback completion with guest-side encoding.

        // 1. Wait for the selected readback fence only after sending the reply.
        decoder_.completeReadback();

        // 2. Post readback data to compress thread
        if (!disableReadback && decoder_.hasReadback()) {
            auto* rawPtr = static_cast<const uint8_t*>(decoder_.getReadbackData());
            uint32_t rawSize = decoder_.getReadbackSize();
            {
                std::lock_guard<std::mutex> lock(cjMutex_);
                compJob_.rawData.assign(rawPtr, rawPtr + rawSize);
                compJob_.w = decoder_.getReadbackWidth();
                compJob_.h = decoder_.getReadbackHeight();
                compJob_.valid = true;
#if VBOXGPU_TIMING
                compJob_.frameId   = decoder_.readyFrameTiming_.frameId;
                compJob_.presentUs = decoder_.readyFrameTiming_.presentUs;
                compJob_.readbackUs = decoder_.readyFrameTiming_.readbackUs;
#endif
            }
            cjCV_.notify_one();
        }

        // Acquire stays synchronous (guest needs imageIndex in response).
        // Only readback wait is deferred — that's the Method-A win.
    }

    // Cleanup
    running_ = false;
    if (dumpFile_) { fclose(dumpFile_); dumpFile_ = nullptr; }
    if (dbgRecordFile_) { fclose(dbgRecordFile_); dbgRecordFile_ = nullptr; }
    decoder_.overlayPresent = {};
    overlay.stop();
    video.close();
    decoder_.cleanup();
    if (clientSock_ != INVALID_SOCKET) {
        closesocket(clientSock_);
        clientSock_ = INVALID_SOCKET;
    }
    // Destroy per-session Vulkan device (keep instance + physDevice shared)
    if (vk_.device) {
        vkDeviceWaitIdle(vk_.device);
        if (vk_.surface) { vkDestroySurfaceKHR(vk_.instance, vk_.surface, nullptr); vk_.surface = VK_NULL_HANDLE; }
        vkDestroyDevice(vk_.device, nullptr);
        vk_.device = VK_NULL_HANDLE;
    }
    // Destroy window immediately so it doesn't linger as "not responding"
    destroySessionWindow();
    fprintf(stderr, "[Session %d] Ended, resources released.\n", id_);
}

void ClientSession::replayLoop() {
    fprintf(stderr, "[Replay] replayLoop: createSessionWindow...\n"); fflush(stderr);
    createSessionWindow();
    fprintf(stderr, "[Replay] replayLoop: createSurface...\n"); fflush(stderr);
    vk_.instance = instance_;
    vk_.physicalDevice = physDevice_;
    createSurface(vk_, hwnd_, hInstance_);
    fprintf(stderr, "[Replay] replayLoop: createLogicalDevice...\n"); fflush(stderr);
    createLogicalDevice(vk_);
    fprintf(stderr, "[Replay] replayLoop: decoder init...\n"); fflush(stderr);
    decoder_.init(vk_.physicalDevice, vk_.device, vk_.graphicsQueue,
                  vk_.graphicsFamily, vk_.surface);
    decoder_.setHwnd(hwnd_);
    fprintf(stderr, "[Replay] replayLoop: init done\n"); fflush(stderr);

    fprintf(stderr, "[Session %d] Replaying %zu batches...\n", id_, replayBatches_.size());

    // Find first batch with a present (setup vs render split)
    size_t setupEnd = 0;
    for (size_t i = 0; i < replayBatches_.size(); i++) {
        // Heuristic: batches after the first large one are render batches
        if (replayBatches_[i].data.size() > 1024 * 1024) { setupEnd = i + 1; break; }
    }
    if (setupEnd == 0) setupEnd = replayBatches_.size();

    // Execute all batches
    for (size_t i = 0; i < replayBatches_.size() && running_; i++) {
        // Pump window messages between batches
        MSG msg;
        while (PeekMessageA(&msg, hwnd_, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }

        fprintf(stderr, "[Replay %d] Batch %zu (%zu bytes)%s\n",
                id_, i, replayBatches_[i].data.size(),
                i < setupEnd ? "" : " [render]");

        if (!decoder_.execute(replayBatches_[i].data.data(), replayBatches_[i].data.size())) {
            fprintf(stderr, "[Replay %d] Batch %zu failed\n", id_, i);
            break;
        }

        // Save screenshot if requested — only via readback (safe), skip direct swapchain copy
        if (saveFramesDir_ && i >= setupEnd) {
            char path[512];
            snprintf(path, sizeof(path), "%s\\replay_%d_batch%zu.bmp", saveFramesDir_, id_, i);
            // captureScreenshot prefers readback; skip if not available to avoid DEVICE_LOST
            if (decoder_.hasReadback())
                decoder_.captureScreenshot(path);
        }
    }

    fprintf(stderr, "[Replay %d] Done.\n", id_);

    // Cleanup (same as live)
    running_ = false;
    decoder_.cleanup();
    if (vk_.device) {
        vkDeviceWaitIdle(vk_.device);
        if (vk_.surface) { vkDestroySurfaceKHR(vk_.instance, vk_.surface, nullptr); vk_.surface = VK_NULL_HANDLE; }
        vkDestroyDevice(vk_.device, nullptr);
        vk_.device = VK_NULL_HANDLE;
    }
    destroySessionWindow();
    fprintf(stderr, "[Session %d] Replay ended, resources released.\n", id_);
}
