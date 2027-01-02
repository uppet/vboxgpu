// VBox GPU Bridge — Vulkan ICD dispatch table.
// Maps Vulkan function names to our proxy implementations.

// Performance switches — sync with host vn_decoder.h
#ifndef VBOXGPU_PERF_DIRTY_TRACK
#define VBOXGPU_PERF_DIRTY_TRACK 1
#endif

#include "icd_dispatch.h"
#include <dwmapi.h>
#include <versionhelpers.h>
#include "../../common/vboxgpu_config.h"
#include <lz4.h>
#include <cstring>
#include <cstdio>
#include <algorithm>
#include <string>
#include <cstddef>
#include <stdexcept>

// MEM_WRITE_WATCH dirty tracking: kernel tracks writes at page granularity;
// GetWriteWatch atomically returns dirty pages and resets tracking.

IcdState g_icd;
#ifdef VBOXGPU_DEBUG_SCREENSHOTS
static std::mutex screenshotMutex;
#endif

// Opt-in test hook. Read two samples after LZ4 decoding, before GDI scaling.
static std::mutex sampleMutex;
static uint32_t sample[5]{};
extern "C" __declspec(dllexport) void vboxGetFrameSample(uint32_t* out) {
    std::lock_guard<std::mutex> guard(sampleMutex);
    memcpy(out, sample, sizeof(sample));
}

// Crash diagnosis: ring buffer of last N ICD calls
static constexpr int TRACE_SIZE = 32;
struct TraceEntry { const char* name; uint32_t arg1; DWORD tid; };
static TraceEntry g_traceRing[TRACE_SIZE] = {};
static volatile long g_traceIdx = 0;
static void icdTrace(const char* name, uint32_t arg1 = 0) {
    long idx = InterlockedIncrement(&g_traceIdx) - 1;
    auto& e = g_traceRing[idx & (TRACE_SIZE - 1)];
    e.name = name; e.arg1 = arg1; e.tid = GetCurrentThreadId();
}
#define ICD_TRACE(name) icdTrace(name)
#define ICD_TRACE1(name, a) icdTrace(name, (uint32_t)(a))

// Quick debug log to file via Win32 API (static CRT fopen unreliable)
static void icdDbg(const char* msg) {
    static char logPath[MAX_PATH] = {0};
    if (logPath[0] == 0 && GetEnvironmentVariableA("VBOXGPU_ICD_LOG", logPath, MAX_PATH) >= MAX_PATH)
        logPath[0] = 0;
    if (logPath[0] == 0) {
        // Prefer host shared folder. If it exists, use it.
        const char* prefPath = "S:\\bld\\vboxgpu\\icd_debug.log";
        DWORD attr = GetFileAttributesA("S:\\bld\\vboxgpu");
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            strcpy_s(logPath, prefPath);
        } else {
            // Fall back to DLL's own directory
            char dllDir[MAX_PATH];
            HMODULE hm = NULL;
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)&icdDbg, &hm);
            GetModuleFileNameA(hm, dllDir, MAX_PATH);
            char* slash = strrchr(dllDir, '\\');
            if (slash) *(slash + 1) = '\0';
            snprintf(logPath, MAX_PATH, "%sicd_debug.log", dllDir);
        }
    }
    HANDLE h = CreateFileA(logPath,
        FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written;
        WriteFile(h, msg, (DWORD)strlen(msg), &written, NULL);
        WriteFile(h, "\r\n", 2, &written, NULL);
        CloseHandle(h);
    }
}

// Lock guard for encoder — DXVK is multithreaded, encoder is not thread-safe
// All encoder access uses encoder.mutex_ — unified single mutex.
// Uses recursive_mutex so QueueSubmit can hold the lock for the full
// flush+submit sequence while internal encoder methods also lock it.
//
// Diagnostic: ENC_LOCK wraps the lock in a class that tracks the outermost
// (depth=1) holder's thread-id + call-site. Watchdog reads these on SILENT
// to identify which call site is blocking the encoder.
namespace { thread_local int g_encoderDepth = 0; }
class EncLockGuard {
public:
    explicit EncLockGuard(const char* site) : site_(site) {
        g_icd.encoder.mutex_.lock();
        if (++g_encoderDepth == 1) {
            g_icd.encoderOwnerTid_.store(GetCurrentThreadId(), std::memory_order_release);
            g_icd.encoderOwnerSite_.store(site_, std::memory_order_release);
        }
    }
    ~EncLockGuard() {
        if (--g_encoderDepth == 0) {
            g_icd.encoderOwnerSite_.store(nullptr, std::memory_order_release);
            g_icd.encoderOwnerTid_.store(0, std::memory_order_release);
        }
        g_icd.encoder.mutex_.unlock();
    }
private:
    const char* site_;
};
#define ENC_LOCK EncLockGuard _enc_lock(__func__)

// --- mappedMutex owner tracking (deadlock diagnostic) ---
// Each lock site sets owner tid+site after acquire and clears before release.
// flushMappedMemory's timeout path reads these to identify the blocker.
enum MappedSite {
    MM_NONE        = 0,
    MM_FLUSH_MEM   = 1, // flushMappedMemory
    MM_BUF_RANGE   = 2, // flushBufferRange snapshot
    MM_FREE_MEM    = 3, // icd_vkFreeMemory cleanup
    MM_MAP_MEM     = 4, // icd_vkMapMemory push_back
    MM_UNMAP_MEM   = 5, // icd_vkUnmapMemory write+erase
    MM_DIAG        = 6, // sendBatchLocked diagnostic
};
namespace {
struct MappedOwnerScope {
    explicit MappedOwnerScope(int site) {
        g_icd.mappedMutexOwnerTid_.store(GetCurrentThreadId(), std::memory_order_release);
        g_icd.mappedMutexOwnerSite_.store(site, std::memory_order_release);
    }
    ~MappedOwnerScope() {
        g_icd.mappedMutexOwnerSite_.store(0, std::memory_order_release);
        g_icd.mappedMutexOwnerTid_.store(0, std::memory_order_release);
    }
};
} // namespace
static const char* mappedSiteName(int s) {
    switch (s) {
        case MM_FLUSH_MEM:  return "flushMappedMemory";
        case MM_BUF_RANGE:  return "flushBufferRange";
        case MM_FREE_MEM:   return "vkFreeMemory";
        case MM_MAP_MEM:    return "vkMapMemory";
        case MM_UNMAP_MEM:  return "vkUnmapMemory";
        case MM_DIAG:       return "sendBatchLocked-diag";
        default:            return "none";
    }
}

// --- Crash dump generation ---
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

static LONG WINAPI crashDumpHandler(EXCEPTION_POINTERS* ep) {
    CreateDirectoryA("S:\\bld\\vboxgpu\\dumps", NULL);
    // Write to icd_crash.dmp with timestamp
    char dmpPath[256];
    SYSTEMTIME st; GetLocalTime(&st);
    wsprintfA(dmpPath, "S:\\bld\\vboxgpu\\dumps\\icd_crash_%02d%02d_%02d%02d%02d.dmp",
        st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    HANDLE hFile = CreateFileA(dmpPath,
        GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei;
        mei.ThreadId = GetCurrentThreadId();
        mei.ExceptionPointers = ep;
        mei.ClientPointers = FALSE;
        BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hFile,
            (MINIDUMP_TYPE)(MiniDumpNormal | MiniDumpWithDataSegs | MiniDumpWithThreadInfo),
            &mei, NULL, NULL);
        CloseHandle(hFile);
        if (!ok) {
            char err[256];
            wsprintfA(err, "[ICD] MiniDumpWriteDump FAILED: GetLastError=%u path=%s", GetLastError(), dmpPath);
            icdDbg(err);
        } else {
            icdDbg(dmpPath);
        }
    } else {
        char err[256];
        wsprintfA(err, "[ICD] CreateFile FAILED for dump: GetLastError=%u", GetLastError());
        icdDbg(err);
    }
    // Dump trace ring buffer for diagnosis
    char buf[512];
    wsprintfA(buf, "[ICD] CRASH: code=0x%08X addr=0x%p tid=%u totalCalls=%ld",
        ep ? ep->ExceptionRecord->ExceptionCode : 0,
        ep ? ep->ExceptionRecord->ExceptionAddress : 0,
        GetCurrentThreadId(), g_traceIdx);
    icdDbg(buf);
    // Dump last TRACE_SIZE calls in order
    long cur = g_traceIdx;
    long start = (cur > TRACE_SIZE) ? (cur - TRACE_SIZE) : 0;
    for (long i = start; i < cur; i++) {
        auto& e = g_traceRing[i & (TRACE_SIZE - 1)];
        if (e.name) {
            wsprintfA(buf, "  [%ld] tid=%u %s arg=%u", i, e.tid, e.name, e.arg1);
            icdDbg(buf);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void writeDumpIcd(EXCEPTION_POINTERS* ep) {
    CreateDirectoryA("S:\\bld\\vboxgpu\\dumps", NULL);
    HANDLE hFile = CreateFileA("S:\\bld\\vboxgpu\\dumps\\icd_crash.dmp",
        GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei;
        if (ep) { mei.ThreadId = GetCurrentThreadId(); mei.ExceptionPointers = ep; mei.ClientPointers = FALSE; }
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hFile,
            (MINIDUMP_TYPE)(MiniDumpNormal | MiniDumpWithDataSegs),
            ep ? &mei : NULL, NULL, NULL);
        CloseHandle(hFile);
    }
}

static void icdTerminateHandler() {
    icdDbg("[ICD] TERMINATE called (uncaught C++ exception?)");
    try { throw; } catch (const std::exception& e) {
        std::string msg = "[ICD] exception: "; msg += e.what();
        icdDbg(msg.c_str());
    } catch (...) {
        icdDbg("[ICD] unknown exception");
    }
    writeDumpIcd(nullptr);
    _exit(42);
}

struct CrashHandlerInstaller {
    CrashHandlerInstaller() {
        CreateDirectoryA("S:\\bld\\vboxgpu\\dumps", NULL);
        SetUnhandledExceptionFilter(crashDumpHandler);
        std::set_terminate(icdTerminateHandler);
        icdDbg("ICD DLL loaded, crash handler installed");
    }
} g_crashHandler;

// Dispatchable handles (VkInstance, VkDevice, VkQueue, VkCommandBuffer)
// The Vulkan loader wraps our handles in its own trampoline objects,
// so we CANNOT embed our ID inside the handle struct.
// Instead we maintain a global pointer→ID mapping.
struct DispatchableHandle {
    void* loaderDisp; // loader writes its dispatch table here (MUST be first)
    uint64_t id;
};

static uint64_t toId(void* handle) {
    if (!handle) return 0;
    return reinterpret_cast<DispatchableHandle*>(handle)->id;
}

// Vulkan loader requires this magic value as the first dword of dispatchable handles (Debug builds assert on it)
#define ICD_LOADER_MAGIC 0x01CDC0DE

static void* makeDispatchable(uint64_t id) {
    auto* h = new DispatchableHandle();
    *reinterpret_cast<uintptr_t*>(h) = ICD_LOADER_MAGIC;
    h->id = id;
    return h;
}

// Non-dispatchable handles: cast uint64_t directly
static uint64_t ndToId(uint64_t handle) { return handle; }
static uint64_t idToNd(uint64_t id) { return id; }

// Forward declaration
static PFN_vkVoidFunction lookupFunc(const char* pName);
static uint32_t VKAPI_CALL icd_vkGetImageViewHandleNVX(VkDevice, const void*);
static VkResult VKAPI_CALL icd_vkGetImageViewAddressNVX(VkDevice, VkImageView, void*);

// --- ICD State ---

bool IcdState::connectToHost(const char* host, uint16_t port) {
    if (!transport.connect(host, port)) { transport.close(); return false; }
    bridge::Adapter a{};
    auto protocol=getenv("VBOXGPU_VIDEO")?vdv::hello:bridge::hello;
    if (!transport.receiveTimeout(10000) ||
        !transport.send(reinterpret_cast<const uint8_t*>(&protocol), sizeof(protocol)) ||
        transport.recv(reinterpret_cast<uint8_t*>(&a), sizeof(a)) != sizeof(a) ||
        a.protocol != protocol || !transport.receiveTimeout(0)) {
        icdDbg("[ICD] Host protocol mismatch or adapter query failed (check VPG2/VPG4 settings)");
        transport.close();
        return false;
    }
    videoEnabled=a.protocol==vdv::hello;
    const char* windows = getenv("VBOXGPU_VIDEO_WINDOWS");
    videoWindowsEnabled = videoEnabled && windows && !strcmp(windows, "1");
    if (getenv("VBOXGPU_BULK_DIR")) {
        transport.receiveTimeout(10000);
        if (!transport.startBulk() || !transport.receiveTimeout(0)) {
            icdDbg("[ICD] bulk share negotiation failed");
            transport.close();
            return false;
        }
        icdDbg("[ICD] bulk share connected");
        if(videoEnabled){
            std::string marker=std::string(getenv("VBOXGPU_BULK_DIR"))+"\\batch-lz4-v1.txt";
            packVideo=GetFileAttributesA(marker.c_str())!=INVALID_FILE_ATTRIBUTES;
        }
        // Only the Win7 game launcher opts in. On this guest the compositor
        // adds several frames after GDI. Windows releases this process's
        // request on exit, including after a crash. Do not change a registry
        // setting or force composition on if it was already off.
        const char* basic = getenv("VBOXGPU_WIN7_BASIC");
        if (basic && !strcmp(basic, "1") && IsWindows7OrGreater() && !IsWindows8OrGreater()) {
            BOOL active = FALSE;
            HRESULT hr = DwmIsCompositionEnabled(&active);
            if (SUCCEEDED(hr) && active) {
                hr = DwmEnableComposition(DWM_EC_DISABLECOMPOSITION);
                if (SUCCEEDED(hr)) hr = DwmIsCompositionEnabled(&active);
            }
            char line[110];
            snprintf(line, sizeof(line), "[ICD] Win7 DWM composition=%d hr=0x%08lx",
                     int(active), (unsigned long)hr);
            icdDbg(line);
        }
    }
    physDeviceProps.vendorID = a.vendor;
    physDeviceProps.deviceID = a.device;
    physDeviceProps.deviceType = static_cast<VkPhysicalDeviceType>(a.type);
    physDeviceProps.driverVersion = a.driverVersion;
    physDeviceProps.apiVersion = std::min(physDeviceProps.apiVersion, a.apiVersion);
    remoteDriverId = static_cast<VkDriverId>(a.driverId);
    for (uint32_t i = 0; i < 7; ++i) {
        const auto& f = a.depthFeatures[i];
        depthFormats[i] = {f[0], f[1], f[2]};
    }
    snprintf(physDeviceProps.deviceName, sizeof(physDeviceProps.deviceName),
             "VBox GPU Bridge (%.220s)", a.name);
    icdDbg(physDeviceProps.deviceName);
    memoryShadows.reserve(256);
    // Initialize shadow pool: reserves 256MB VA for all HOST_VISIBLE shadows.
    // Reduces VA fragmentation (single VirtualAlloc instead of hundreds) and
    // enables single-call GetWriteWatch per flush.
    if (!shadowPool.init()) {
        icdDbg("[ICD] ShadowPool init FAILED — falling back to per-allocation VirtualAlloc");
    }
    // Pre-reserve encoder buffer to avoid OOM from vector reallocation
    // during DXVK init (hundreds of CreateImage/CreateShader accumulate
    // before first QueueSubmit). Must reserve early while VA space is clean.
    encoder.w_.buffer().reserve(16 * 1024 * 1024);  // 16MB
    connected = true;
    startRecvThread();
    startWatchdog();
    return true;
}

void IcdState::flushBufferRange(uint64_t bufferId, VkDeviceSize offset, VkDeviceSize range) {
    wdCounters_[WD_FLUSH_BUF_RANGE].fetch_add(1, std::memory_order_relaxed);
    // Snapshot the binding under the bufferBindingsMutex_ to avoid concurrent
    // unordered_map rehash from another thread invalidating our iterator.
    uint64_t memId = 0;
    VkDeviceSize memBase = 0;
    {
        std::lock_guard<std::mutex> lock(bufferBindingsMutex_);
        auto bit = bufferBindings.find(bufferId);
        if (bit == bufferBindings.end()) {
#ifdef VBOXGPU_VERBOSE
            static int miss = 0;
            if (miss++ < 10) icdDbg(("[ICD] flushBufRange MISS: buf=" + std::to_string(bufferId) + " NOT in bufferBindings").c_str());
#endif
            return;
        }
        memId = bit->second.memoryId;
        memBase = bit->second.memoryOffset;
    }

    // Copy data under mappedMutex, then call encoder outside the lock.
    // This avoids ABBA deadlock: QueueSubmit holds encoder.mutex_ then
    // locks mappedMutex, while this path would lock mappedMutex then
    // encoder.mutex_ (via cmdWriteMemory's ENC_GUARD).
    uint64_t foundMemId = 0;
    VkDeviceSize foundDataStart = 0;
    uint32_t foundSz = 0;
    std::vector<uint8_t> dataCopy;
    {
        std::lock_guard<std::timed_mutex> lock(mappedMutex);
        MappedOwnerScope _mlo(MM_BUF_RANGE);
        for (auto& m : mappedRegions) {
            if (m.memoryId != memId) continue;
            VkDeviceSize dataStart = memBase + offset;
            VkDeviceSize dataEnd = (range == VK_WHOLE_SIZE) ? m.offset + m.size : dataStart + range;
            if (dataStart >= m.offset && dataStart < m.offset + m.size) {
                VkDeviceSize localOff = dataStart - m.offset;
                uint32_t sz = (uint32_t)(dataEnd - dataStart);
                if (sz > m.size - localOff) sz = (uint32_t)(m.size - localOff);
#ifdef VBOXGPU_VERBOSE
                static int flushOk = 0;
                if (flushOk++ < 10 || sz > 100000)
                    icdDbg(("[ICD] flushBufRange OK: buf=" + std::to_string(bufferId) + " mem=" + std::to_string(memId) + " off=" + std::to_string(dataStart) + " sz=" + std::to_string(sz)).c_str());
#endif
                foundMemId = memId;
                foundDataStart = dataStart;
                foundSz = sz;
                dataCopy.assign((const uint8_t*)m.ptr + localOff,
                                (const uint8_t*)m.ptr + localOff + sz);
                break;
            }
        }
    }
    // Encoder call outside mappedMutex — lock order is now always
    // encoder.mutex_ → mappedMutex (never reversed).
    if (foundSz > 0) {
        encoder.cmdWriteMemory(foundMemId, foundDataStart, foundSz, dataCopy.data());
        return;
    }
#ifdef VBOXGPU_VERBOSE
    // Fell through — buffer binding found but no matching mapped region
    static int mapMiss = 0;
    if (mapMiss++ < 10)
        icdDbg(("[ICD] flushBufRange MAP MISS: buf=" + std::to_string(bufferId)
                + " mem=" + std::to_string(memId) + " off=" + std::to_string(offset)
                + " range=" + std::to_string(range) + " mappedCount=" + std::to_string(mappedRegions.size())).c_str());
#endif
}

void IcdState::flushMappedMemory() {
    // Use try_lock_for so we can dump the current owner if blocked too long.
    // Without this, ABBA deadlocks appear as silent hangs in tcp_recv.
    std::unique_lock<std::timed_mutex> lock(mappedMutex, std::defer_lock);
    auto t0 = std::chrono::steady_clock::now();
    if (!lock.try_lock_for(std::chrono::seconds(2))) {
        uint32_t ownerTid = mappedMutexOwnerTid_.load(std::memory_order_acquire);
        int      ownerSite = mappedMutexOwnerSite_.load(std::memory_order_acquire);
        char buf[256];
        snprintf(buf, sizeof(buf),
            "[ICD-DEADLOCK] flushMappedMemory blocked >2s; mappedMutex owner: tid=%u site=%s; self tid=%u",
            ownerTid, mappedSiteName(ownerSite), GetCurrentThreadId());
        icdDbg(buf);
        // Continue waiting — print again every 2s until acquired.
        while (!lock.try_lock_for(std::chrono::seconds(2))) {
            ownerTid  = mappedMutexOwnerTid_.load(std::memory_order_acquire);
            ownerSite = mappedMutexOwnerSite_.load(std::memory_order_acquire);
            auto blockMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            snprintf(buf, sizeof(buf),
                "[ICD-DEADLOCK] flushMappedMemory still blocked %lldms; owner tid=%u site=%s",
                (long long)blockMs, ownerTid, mappedSiteName(ownerSite));
            icdDbg(buf);
        }
        auto blockMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        snprintf(buf, sizeof(buf),
            "[ICD-DEADLOCK] flushMappedMemory acquired after %lldms",
            (long long)blockMs);
        icdDbg(buf);
    }
    MappedOwnerScope _mlo(MM_FLUSH_MEM);
#if VBOXGPU_PERF_DIRTY_TRACK
    // Two-pass GetWriteWatch: catches concurrent DXVK writes during flush.
    // Pass 1: GetWriteWatch(RESET) → collect + send dirty pages.
    // Pass 2: GetWriteWatch(RESET) again → catch pages written during pass 1.
    // Fixes gun model mask offset caused by stale MVP matrix (CS thread writes
    // constant buffer page AFTER pass 1 reset → page missed in single-pass).

    auto collectAndSendDirty = [&]() -> size_t {
        size_t totalPages = 0;
        struct ShadowDirty { std::vector<uintptr_t> offsets; };
        std::unordered_map<uint64_t, ShadowDirty> dirtyMap;

        // --- Phase 1a: Pool dirty pages (single GetWriteWatch) ---
        std::vector<uint64_t> poolPageOffsets;
        shadowPool.getDirtyPages(poolPageOffsets);

        if (!poolPageOffsets.empty()) {
            void* poolBase = shadowPool.base();
            for (auto& [memId, shadow] : memoryShadows) {
                if (!shadow.ptr) continue;
                if (!shadowPool.contains(shadow.ptr)) continue;
                if (shadow.size > VBOXGPU_DIRTY_TRACK_SIZE_LIMIT) {
                    ResetWriteWatch(shadow.ptr, (SIZE_T)shadow.size);
                    continue;
                }

                uint64_t shadowStart = (uint64_t)((uint8_t*)shadow.ptr - (uint8_t*)poolBase);
                uint64_t shadowEnd = shadowStart + shadow.size;

                // Binary search poolPageOffsets for entries in [shadowStart, shadowEnd)
                auto it = std::lower_bound(poolPageOffsets.begin(),
                    poolPageOffsets.end(), shadowStart);
                if (it == poolPageOffsets.end() || *it >= shadowEnd) continue;
                auto& info = dirtyMap[memId];
                while (it != poolPageOffsets.end() && *it < shadowEnd) {
                    info.offsets.push_back((uintptr_t)(*it - shadowStart));
                    ++totalPages;
                    ++it;
                }
            }
        }

        // --- Phase 1b: Fallback shadows (per-shadow GetWriteWatch) ---
        for (auto& [memId, shadow] : memoryShadows) {
            if (!shadow.ptr) continue;
            if (shadow.size > VBOXGPU_DIRTY_TRACK_SIZE_LIMIT) {
                ResetWriteWatch(shadow.ptr, (SIZE_T)shadow.size);
                continue;
            }
            if (shadowPool.contains(shadow.ptr)) continue; // handled by pool path

            ULONG_PTR maxPages = (ULONG_PTR)((shadow.size + 4095) / 4096);
            static thread_local std::vector<void*> pages;
            if (pages.size()<maxPages) pages.resize(maxPages);
            ULONG_PTR count = maxPages;
            ULONG granularity = 0;
            UINT res = GetWriteWatch(WRITE_WATCH_FLAG_RESET,
                                      shadow.ptr, (SIZE_T)shadow.size,
                                      pages.data(), &count, &granularity);
            if (res != 0 || count == 0) continue;
            auto& info = dirtyMap[memId];
            info.offsets.reserve(count);
            uintptr_t base = (uintptr_t)shadow.ptr;
            for (ULONG_PTR i = 0; i < count; i++) {
                info.offsets.push_back((uintptr_t)pages[i] - base);
                ++totalPages;
            }
        }

        // --- Phase 2: Emit WriteMemory for dirty pages overlapping mapped regions ---
        for (auto& m : mappedRegions) {
            if (m.size > VBOXGPU_DIRTY_TRACK_SIZE_LIMIT) continue;
            auto dit = dirtyMap.find(m.memoryId);
            if (dit == dirtyMap.end()) continue;
            auto sit = memoryShadows.find(m.memoryId);
            if (sit == memoryShadows.end()) continue;
            auto& shadow = sit->second;

            VkDeviceSize regStart = m.offset;
            VkDeviceSize regEnd = m.offset + m.size;
            VkDeviceSize runStart = VK_WHOLE_SIZE, runEnd = 0;

            for (auto off : dit->second.offsets) {
                VkDeviceSize pageStart = (VkDeviceSize)off;
                VkDeviceSize pageEnd = pageStart + 4096;
                if (pageEnd <= regStart || pageStart >= regEnd) continue;
                VkDeviceSize clipStart = pageStart < regStart ? regStart : pageStart;
                VkDeviceSize clipEnd = pageEnd > regEnd ? regEnd : pageEnd;

                if (runStart == VK_WHOLE_SIZE) {
                    runStart = clipStart; runEnd = clipEnd;
                } else if (clipStart <= runEnd) {
                    if (clipEnd > runEnd) runEnd = clipEnd;
                } else {
                    encoder.cmdWriteMemory(m.memoryId, runStart, (uint32_t)(runEnd - runStart),
                                           (const uint8_t*)shadow.ptr + runStart);
                    runStart = clipStart; runEnd = clipEnd;
                }
            }
            if (runStart != VK_WHOLE_SIZE)
                encoder.cmdWriteMemory(m.memoryId, runStart, (uint32_t)(runEnd - runStart),
                                       (const uint8_t*)shadow.ptr + runStart);
        }
        return totalPages;
    };

    size_t pass2Pages = 0, pass3Pages = 0;  // diagnostic: track multi-pass effectiveness
    const size_t firstPages = collectAndSendDirty();
    // Stop rescanning the full write-watch pool once a video pass is clean.
    const bool earlyOut = videoWindowsEnabled;
    if (!earlyOut || firstPages) pass2Pages = collectAndSendDirty();
    if (!earlyOut || pass2Pages) pass3Pages = collectAndSendDirty();
    static uint32_t pass3HitCount = 0;
    if (pass3Pages > 0 && pass3HitCount < 20) {
        char buf[128];
        snprintf(buf, sizeof(buf), "[ICD] PASS3-HIT: %zu pages in pass 3 (pass2=%zu) count=%u",
                 pass3Pages, pass2Pages, pass3HitCount);
        icdDbg(buf);
        pass3HitCount++;
    }
#else
    // Full flush: send ALL mapped regions regardless of size.
    // Slow for complex games (144MB+ batch for UltraKill) but guaranteed correct.
    for (auto& m : mappedRegions) {
        encoder.cmdWriteMemory(m.memoryId, m.offset, (uint32_t)m.size, m.ptr);
    }
#endif
}

// Forward declarations for counted stub infrastructure (defined near lookupFunc)
#define STUB_SLOTS 128
extern std::atomic<uint64_t> s_stubCounts[STUB_SLOTS];
extern const char*           s_stubNames[STUB_SLOTS];

bool IcdState::sendBatchLocked(bool isPresent, uint64_t firstSet) {
    if (deviceLost_.load(std::memory_order_acquire)) return false;
    ICD_TRACE1("sendBatch", isPresent ? 1 : 0);
    // Caller MUST hold encoder.mutex_
    uint32_t seqId = nextSeqId_++;
#if VBOXGPU_TIMING
    uint64_t t0 = rtNowUs();
    encoder.cmdBridgeTimingSeqUnlocked(seqId, t0);
    RT_LOG(seqId, "T1", "sendBatch %zu bytes present=%d", encoder.size(), (int)isPresent);
#endif
    uint64_t tEncodeStart = rtNowUs();
    encoder.cmdEndOfStreamUnlocked();
    uint64_t tEncodeEnd = rtNowUs();
    size_t sendSize = encoder.size();
    if (sendSize > bridge::maxBatchBytes) {
        triggerDeviceLost("single command batch exceeds 256 MiB host limit");
        return false;
    }
    uint64_t tTcpStart = rtNowUs();
    sendInFlightTid_.store(GetCurrentThreadId(), std::memory_order_release);
    sendStartUs_.store(tTcpStart, std::memory_order_release);
    sendBytesInFlight_.store((uint32_t)sendSize, std::memory_order_release);
    // Queue before send: a loopback response may arrive before send returns.
    {
        std::lock_guard<std::mutex> lock(pendingQueueMutex_);
        if (deviceLost_) return false;
        pendingResponseQueue_.push({isPresent, seqId, tTcpStart, firstSet});
    }
    // Keep each batch atomic. Avoid the shared-folder transfer of large
    // zero-filled pages and UI uploads. The marker belongs to this Host run.
    const uint8_t* payload=encoder.data();
    size_t wire=sendSize;
    if(packVideo && sendSize>=(128u<<10)){
        size_t capacity=(std::min)(sendSize*7/8,size_t((40u<<20)-8));
        if(videoUpload.size()<capacity+8)videoUpload.resize(capacity+8);
        int compressed=LZ4_compress_fast(reinterpret_cast<const char*>(payload),
            reinterpret_cast<char*>(videoUpload.data()+8),int(sendSize),int(capacity),6);
        if(compressed>0){
            auto size=uint32_t(sendSize);
            memcpy(videoUpload.data(),&vdv::packedBatch,4);
            memcpy(videoUpload.data()+4,&size,4);
            payload=videoUpload.data();
            wire=compressed+8;
        }
        if(sendSize>=(4u<<20)){
            char line[100];
            snprintf(line,sizeof(line),"[VideoUpload] raw=%zu wire=%zu seq=%u",sendSize,wire,seqId);
            icdDbg(line);
        }
    }
    bool ok = transport.send(payload, wire);
    uint64_t tTcpEnd = rtNowUs();
    sendInFlightTid_.store(0, std::memory_order_release);
    sendStartUs_.store(0, std::memory_order_release);
    sendBytesInFlight_.store(0, std::memory_order_release);
    // Diagnostic: log any send taking longer than 50ms — that indicates host
    // TCP recv buffer pressure or host worker stalled.
    if (tTcpEnd - tTcpStart > 50000) {
        char buf[160];
        snprintf(buf, sizeof(buf),
            "[ICD] SLOW SEND: %.2fms size=%zu present=%d seq=%u",
            (tTcpEnd - tTcpStart) / 1000.0, sendSize, (int)isPresent, seqId);
        icdDbg(buf);
    }
    // Keep the steady-state buffer, but release very large level uploads on Win32.
    auto& storage = encoder.w_.buffer();
    if (storage.capacity() > ((packVideo?80u:24u) << 20)) std::vector<uint8_t>().swap(storage);
    else storage.clear();
    if (!ok) {
        icdDbg(("[ICD] sendBatch FAILED: size=" + std::to_string(sendSize) + " present=" + std::to_string((int)isPresent)).c_str());
        triggerDeviceLost("transport.send failed");
        return false;
    }
    // Periodic diagnostic: map sizes + timing every 300 frames.
    // Lock order convention (matches QueueSubmit / 5c3c2c0 ABBA fix):
    //   encoder.mutex_ (held by sendBatchLocked caller) → mappedMutex
    //   encoder.mutex_ → descSetSeenMutex_
    // Never acquire encoder.mutex_ while holding either of the above.
    if (seqId % 300 == 0) {
        size_t shadowTotal = 0, shadowCount = 0, mappedCount = 0;
        {
            std::lock_guard<std::timed_mutex> lock(mappedMutex);
            MappedOwnerScope _mlo(MM_DIAG);
            shadowCount = memoryShadows.size();
            for (auto& [id, s] : memoryShadows) shadowTotal += s.size;
            mappedCount = mappedRegions.size();
        }
        double encUs = (double)(tEncodeEnd - tEncodeStart);
        double tcpUs = (double)(tTcpEnd - tTcpStart);
        size_t bbSize = 0;
        {
            std::lock_guard<std::mutex> lock(bufferBindingsMutex_);
            bbSize = bufferBindings.size();
        }
        char diag[512];
        snprintf(diag, sizeof(diag),
            "[ICD-DIAG seq=%u] maps: mr=%zu ms=%zu shMB=%zu bdaR=%zu bdaC=%zu"
            " if=%zu ims=%zu bs=%zu bb=%zu"
            " time: flush=%lluus enc=%.0fus tcp=%.0fus rtt=%lluus dec=%lluus sz=%zu",
            seqId,
            mappedCount, shadowCount, shadowTotal / (1024*1024),
            bdaRecorded_.size(), bdaCache.size(),
            imageFormats.size(), imageRequirements.size(),
            bufferSizes.size(), bbSize,
            (unsigned long long)g_icd.lastFlushUs_.load(std::memory_order_relaxed),
            encUs, tcpUs,
            (unsigned long long)g_icd.lastRoundTripUs_.load(std::memory_order_relaxed),
            (unsigned long long)g_icd.lastDecompressUs_.load(std::memory_order_relaxed),
            sendSize);
        icdDbg(diag);
        // Stale descriptor set census
        uint32_t staleAge = seqId > 300 ? seqId - 300 : 0;
        size_t staleCount = 0, totalCount = 0;
        {
            std::lock_guard<std::mutex> lock(g_icd.descSetSeenMutex_);
            totalCount = g_icd.descSetLastSeen_.size();
            for (auto& [id, lastSeq] : g_icd.descSetLastSeen_)
                if (lastSeq < staleAge) staleCount++;
        }
        snprintf(diag, sizeof(diag),
            "[ICD-DIAG-stale seq=%u] descSets: total=%zu stale(>300)=%zu",
            seqId, totalCount, staleCount);
        icdDbg(diag);
        // Stub function census — print any stub that has been called since last dump
        for (int i = 0; i < STUB_SLOTS; i++) {
            uint64_t n = s_stubCounts[i].load(std::memory_order_relaxed);
            if (n == 0) continue;
            const char* fnName = s_stubNames[i] ? s_stubNames[i] : "?";
            snprintf(diag, sizeof(diag),
                "[ICD-DIAG-stub seq=%u] %s: %llu", seqId, fnName, (unsigned long long)n);
            icdDbg(diag);
        }
    }
    return true;
}

bool IcdState::sendBatch(bool isPresent) {
    std::lock_guard<std::recursive_mutex> lock(encoder.mutex_);
    return sendBatchLocked(isPresent);
}

void IcdState::startRecvThread() {
    recvRunning_ = true;
    recvThread_ = std::thread([this]{ recvLoop(); });
}

void IcdState::stopRecvThread() {
    recvRunning_ = false;
    transport.close(); // unblocks any pending recv
    if (recvThread_.joinable()) recvThread_.join();
    if (paintThread.joinable()) {
        SetEvent(paintReady);
        paintThread.join();
        CloseHandle(paintReady);
        paintReady = nullptr;
    }
}

void IcdState::startWatchdog() {
    wdRunning_ = true;
    wdThread_ = std::thread([this]{ watchdogLoop(); });
}

void IcdState::stopWatchdog() {
    wdRunning_ = false;
    if (wdThread_.joinable()) wdThread_.join();
}

void IcdState::watchdogLoop() {
    static const char* const NAMES[WD_COUNT] = {
        "QSub", "QSub2", "QPres", "AcqImg", "WaitF", "FStat",
        "GetSemCV", "WaitSem", "SigSem", "Map", "Unmap", "Free",
        "UpdDesc", "BegCB", "EndCB", "RstF", "FlushBufR"
    };
    uint64_t prev[WD_COUNT] = {};
    int silentTicks = 0;
    // A paused, minimized or prewarmed video player may legitimately be
    // idle or hidden. Leave its window lifecycle to the browser. Keep the
    // transport watchdog active.
    if (videoWindowsEnabled)
        icdDbg(("[ICD-WD] Multi-window video pid=" + std::to_string(GetCurrentProcessId()) +
                " game window recovery off").c_str());
    while (wdRunning_) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (!wdRunning_) break;
        uint64_t cur[WD_COUNT];
        bool anyDelta = false;
        for (int i = 0; i < WD_COUNT; i++) {
            cur[i] = wdCounters_[i].load(std::memory_order_relaxed);
            if (cur[i] != prev[i]) anyDelta = true;
        }

        // (R8) Top-level-window-gone detector. Symptom: game's only
        // top-level hwnd was destroyed (Unity internal failure) but the
        // process is still running with ICD/DXVK threads ticking. User
        // sees nothing on desktop, alt-tab can't reach the game. Most
        // recovery hacks (KICK/WM_ACTIVATE/SW_RESTORE) are no-ops because
        // there's no hwnd to target. After 10s with zero visible top-level
        // windows for this process, force-exit so the user can restart.
        // Offscreen applications (e.g. ANGLE GPU subprocesses) never own a
        // presentation window. Absence is only meaningful after a swapchain.
        if (!videoWindowsEnabled && hasPresentedWindow_.load(std::memory_order_acquire)) {
            static int noHwndTicks = 0;
            int visTop = 0;
            EnumWindows([](HWND h, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<int*>(lp);
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                if (pid == GetCurrentProcessId() && IsWindowVisible(h)) {
                    (*c)++;
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&visTop));
            if (visTop == 0) {
                noHwndTicks++;
                if (noHwndTicks == 10) {
                    icdDbg("[ICD-WD] DEADLOCK: process has 0 visible top-level "
                           "windows for 10s — forcing exit so user can restart");
                    triggerDeviceLost("no visible top-level hwnd (R8)");
                    transport.close();
                    // give DXVK / mono a moment to unwind on devicelost
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                    ExitProcess(0xC0000005); // signal as crash so OS may surface a dialog
                }
            } else {
                noHwndTicks = 0;
            }
        }

        // (R7) Send-stuck detector. transport.send() is blocking; if host
        // half-closes the socket (or worker process crashes mid-transfer),
        // TCP write blocks until OS keepalive (default 2 hours). All ICD
        // entries that need encoder.mutex_ wait behind the stuck send →
        // every counter freezes including UpdDesc/BegCB → user sees full
        // hang. Observed: SILENT 27355s with send tid=147996 elapsed_us=
        // 27385275286 (7.6 hours of TCP send stuck).
        {
            uint32_t sndTid = sendInFlightTid_.load(std::memory_order_acquire);
            uint64_t sndStart = sendStartUs_.load(std::memory_order_acquire);
            if (sndTid != 0 && sndStart != 0) {
                uint64_t elapsedUs = rtNowUs() - sndStart;
                if (elapsedUs > 5'000'000ULL &&
                    !deviceLost_.load(std::memory_order_acquire)) {
                    char buf[256];
                    snprintf(buf, sizeof(buf),
                        "[ICD-WD] DEADLOCK: send stuck %.2fs (tid=%u bytes=%u)"
                        " → tripping device-lost + closing transport",
                        elapsedUs / 1e6, sndTid,
                        sendBytesInFlight_.load(std::memory_order_acquire));
                    icdDbg(buf);
                    triggerDeviceLost("send stuck > 5s (R7)");
                    // close transport so the stuck send() returns with error
                    transport.close();
                }
            }
        }

        // (R6) Submit-starve deadlock detector. Symptom observed in
        // UltraKill 4:3 resolution switch: main thread spin-waits in Unity
        // SetResolution; cs thread keeps recording UpdDesc/BegCB but
        // submit/queue threads never advance. QSub2/QPres/AcqImg stop
        // changing while UpdDesc/BegCB/FlushBufR keep growing → Unity is
        // in a livelock the ICD cannot break with KICK or WM_ACTIVATE.
        // Recovery: trip deviceLost_ → vkBeginCommandBuffer returns
        // VK_ERROR_DEVICE_LOST → DXVK propagates DXGI_ERROR_DEVICE_REMOVED
        // → game's D3D11 error path resets the device.
        {
            static uint64_t qsub2_history[15] = {};
            static int qsub2_history_idx = 0;
            static bool deadlock_armed = false;
            qsub2_history[qsub2_history_idx] = cur[WD_QUEUE_SUBMIT2];
            qsub2_history_idx = (qsub2_history_idx + 1) % 15;
            // After 15 samples (15 seconds), check: all same value?
            bool qsub2_frozen = true;
            for (int i = 1; i < 15; i++) {
                if (qsub2_history[i] != qsub2_history[0]) {
                    qsub2_frozen = false; break;
                }
            }
            // Confirm cs activity (UpdDesc or BegCB increasing) so we
            // don't false-trigger on normal idle (e.g. window minimized
            // with no work).
            bool cs_busy = (cur[WD_UPDATE_DESC_SETS] != prev[WD_UPDATE_DESC_SETS]) ||
                           (cur[WD_BEGIN_CB] != prev[WD_BEGIN_CB]);
            if (qsub2_frozen && cs_busy && cur[WD_QUEUE_SUBMIT2] > 0 &&
                !deviceLost_.load(std::memory_order_acquire) && !deadlock_armed) {
                deadlock_armed = true;
                char buf[256];
                snprintf(buf, sizeof(buf),
                    "[ICD-WD] DEADLOCK: QSub2=%llu frozen 15s, cs still busy "
                    "(UpdDesc/BegCB increasing) → tripping device-lost to let "
                    "game reset",
                    (unsigned long long)cur[WD_QUEUE_SUBMIT2]);
                icdDbg(buf);
                triggerDeviceLost("submit-starve livelock (R6)");
            }
        }
        if (!anyDelta) {
            silentTicks++;
            // Only log on transition into silence and every 5s while silent
            if (silentTicks == 1 || silentTicks % 5 == 0) {
                const char* encSite = encoderOwnerSite_.load(std::memory_order_acquire);
                uint32_t encTid = encoderOwnerTid_.load(std::memory_order_acquire);
                uint32_t sndTid = sendInFlightTid_.load(std::memory_order_acquire);
                uint64_t sndStart = sendStartUs_.load(std::memory_order_acquire);
                uint32_t sndBytes = sendBytesInFlight_.load(std::memory_order_acquire);
                uint64_t sndElapsedUs = (sndTid != 0 && sndStart != 0)
                                            ? (rtNowUs() - sndStart) : 0;

                char buf[1024];
                int n = snprintf(buf, sizeof(buf),
                    "[ICD-WD] SILENT %ds;"
                    " mapped: owner tid=%u site=%s;"
                    " encoder: owner tid=%u site=%s;"
                    " send: tid=%u bytes=%u elapsed_us=%llu;"
                    " cumulative:",
                    silentTicks,
                    mappedMutexOwnerTid_.load(std::memory_order_acquire),
                    mappedSiteName(mappedMutexOwnerSite_.load(std::memory_order_acquire)),
                    encTid, encSite ? encSite : "none",
                    sndTid, sndBytes, (unsigned long long)sndElapsedUs);
                for (int i = 0; i < WD_COUNT && n < (int)sizeof(buf) - 1; i++) {
                    n += snprintf(buf + n, sizeof(buf) - n, " %s=%llu",
                        NAMES[i], (unsigned long long)cur[i]);
                }
                icdDbg(buf);
            }

            // (R2) Idle-pipeline kick. The most common SILENT pattern is:
            //   main thread blocked in NtUserGetMessage → no D3D11 calls →
            //   DXVK cs queue empty → cs/submit/queue threads all wait on
            //   internal condvars → ICD never sees a new batch.
            // No mutex / send in flight, no error — just nothing pushing the
            // pipeline forward. Posting a non-blocking WM_NULL plus marking
            // the client area dirty forces GetMessage to return so Unity's
            // main loop can run one more iteration and re-enter the render
            // path. Harmless if Unity is healthy (WM_NULL is consumed silently).
            //
            // Escalation:
            //   silent==3s : single WM_NULL
            //   silent==5s : WM_NULL + InvalidateRect (force WM_PAINT)
            //   every 3s thereafter: repeat InvalidateRect
            // Skip if presentHwnd not yet known (DLL just loaded) or if the
            // window is gone (kick would be a no-op anyway).
            HWND hw = presentHwnd;
            // (R2.6) Aggressive KICK: trigger at silentTicks==1 (was ==3),
            // every second thereafter. User's observation: a healthy
            // resolution switch responds in <1s, so any SILENT >=1s is
            // already user-visible freeze — wake immediately rather than
            // tolerating 3s of idle "in case it's a brief lull".
            //   silent==1s : PostMessage + PostThreadMessage
            //   silent>=2s : add InvalidateRect (force WM_PAINT)
            bool doKick   = !videoWindowsEnabled && hw && (silentTicks >= 1);
            bool forcePaint = (silentTicks >= 2);
            if (doKick) {
                struct KickCtx {
                    int silent;
                    bool forcePaint;
                    int posted;          // PostMessage(hwnd) successes
                    int invalidated;
                    int threadPosted;    // PostThreadMessage successes
                };
                KickCtx ctx { silentTicks, forcePaint, 0, 0, 0 };
                EnumWindows([](HWND h, LPARAM lp) -> BOOL {
                    auto* c = reinterpret_cast<KickCtx*>(lp);
                    DWORD pid = 0;
                    DWORD tid = GetWindowThreadProcessId(h, &pid);
                    if (pid != GetCurrentProcessId()) return TRUE;
                    if (!IsWindowVisible(h)) return TRUE;
                    if (PostMessageW(h, WM_NULL, 0, 0)) c->posted++;
                    if (c->forcePaint) {
                        if (InvalidateRect(h, nullptr, FALSE)) c->invalidated++;
                    }
                    // Wake the owner thread directly. If main thread is
                    // blocked on a Wait that doesn't service hwnd queue
                    // (e.g. NtWaitForMultipleObjects inside DXVK / OBS hook),
                    // PostThreadMessage queues a WM_NULL into the thread's
                    // input-message queue which can also unblock GetMessage.
                    if (tid) {
                        if (PostThreadMessageW(tid, WM_NULL, 0, 0)) c->threadPosted++;
                    }
                    return TRUE;
                }, reinterpret_cast<LPARAM>(&ctx));

                // Also include presentHwnd directly even if not visible —
                // covers child / hidden / cloaked DXGI hwnds the enumeration
                // skipped.
                if (hw && IsWindow(hw)) {
                    PostMessageW(hw, WM_NULL, 0, 0);
                    if (forcePaint) InvalidateRect(hw, nullptr, FALSE);
                }

                // (R2.7) WM_ACTIVATE clears Unity's paused flag for windows
                // that lost focus but stayed visible.
                // (R2.8) If the window is *minimized*, sending WM_ACTIVATE
                // does nothing — Unity will still see IsIconic==true and
                // re-enter WaitMessage. Observed in 1920x1080→800x600
                // switches: KICK log shows iconic=1, cumulative QSub2 only
                // advances 4-8/2s. The fix is to force-restore: ShowWindow
                // with SW_RESTORE synthesizes WM_SHOWWINDOW/WM_SIZE and
                // returns the window from iconic state. Same-process call,
                // no permission issues. Restore is in-process so user
                // expectation matches (they're trying to use the game).
                int restored = 0;
                EnumWindows([](HWND h, LPARAM lp) -> BOOL {
                    auto* ctr = reinterpret_cast<int*>(lp);
                    DWORD pid = 0;
                    GetWindowThreadProcessId(h, &pid);
                    if (pid != GetCurrentProcessId()) return TRUE;
                    // Force-restore any iconic top-level window in our
                    // process — covers the case where Windows / Unity put
                    // the game window in iconic state after a problematic
                    // resize.
                    if (IsWindow(h) && IsIconic(h)) {
                        ShowWindow(h, SW_RESTORE);
                        (*ctr)++;
                    }
                    // Activate-side wake (visible-but-not-foreground case).
                    if (IsWindowVisible(h) && !IsIconic(h)) {
                        PostMessageW(h, WM_ACTIVATEAPP, TRUE, 0);
                        PostMessageW(h, WM_ACTIVATE, WA_ACTIVE, 0);
                    }
                    return TRUE;
                }, reinterpret_cast<LPARAM>(&restored));
                if (restored > 0) {
                    char rbuf[128];
                    snprintf(rbuf, sizeof(rbuf),
                        "[ICD-WD] KICK: SW_RESTORE %d iconic window(s)", restored);
                    icdDbg(rbuf);
                }

                // Throttle log to 1s, 2s, 5s, 10s, ... so we don't spam.
                bool shouldLog = (silentTicks == 1 || silentTicks == 2 ||
                                  silentTicks == 5 || silentTicks % 5 == 0);
                if (shouldLog) {
                    char kbuf[256];
                    snprintf(kbuf, sizeof(kbuf),
                        "[ICD-WD] KICK %ds presentHwnd=%p iconic=%d posted=%d threadPosted=%d invalidated=%d%s",
                        silentTicks, (void*)hw,
                        (hw && IsWindow(hw) && IsIconic(hw)) ? 1 : 0,
                        ctx.posted, ctx.threadPosted, ctx.invalidated,
                        forcePaint ? " (WM_PAINT forced)" : "");
                    icdDbg(kbuf);
                }
            }
        } else {
            if (silentTicks > 0) {
                char buf[128];
                snprintf(buf, sizeof(buf), "[ICD-WD] resumed after %ds silence", silentTicks);
                icdDbg(buf);
            }
            silentTicks = 0;
            // Periodic delta log every 5s when active so we have a trace baseline
            static int activeTick = 0;
            if (++activeTick % 5 == 0) {
                char buf[768];
                int n = snprintf(buf, sizeof(buf), "[ICD-WD] delta(/5s):");
                for (int i = 0; i < WD_COUNT && n < (int)sizeof(buf) - 1; i++) {
                    uint64_t d = cur[i] - prev[i];
                    if (d > 0)
                        n += snprintf(buf + n, sizeof(buf) - n, " %s=+%llu",
                            NAMES[i], (unsigned long long)d);
                }
                icdDbg(buf);
            }
        }
        for (int i = 0; i < WD_COUNT; i++) prev[i] = cur[i];
    }
}

void IcdState::triggerDeviceLost(const char* reason) {
    bool expected = false;
    if (!deviceLost_.compare_exchange_strong(expected, true))
        return; // already triggered, idempotent
    icdDbg((std::string("[ICD] DEVICE_LOST: ") + (reason ? reason : "?")).c_str());
    // Close transport so any in-flight send() returns immediately.
    transport.close();
    // Drain pending response queue — recv thread will exit, no one will pop.
    {
        std::lock_guard<std::mutex> ql(pendingQueueMutex_);
        while (!pendingResponseQueue_.empty()) pendingResponseQueue_.pop();
    }
    // Wake every blocked waiter so they observe deviceLost_ and bail out.
    {
        std::lock_guard<std::mutex> al(acquireMutex_);
        imageIndexReady_ = true; // forces predicate to release
    }
    acquireCV_.notify_all();
    bdaCV_.notify_all();
    downloadCV_.notify_all();
    std::lock_guard<std::mutex> lock(allocMutex_);
    allocCV_.notify_all();
}

// Periodic totals, never log media data. Encoder lock serializes RPC timings.
namespace {
struct VideoTimes {
    uint64_t start=0, rpc[11]{}, calls[11]{}, watch=0, submits=0, download=0, waits=0;
    std::atomic<uint64_t> raw{0},wire{0};
    void report(uint64_t now) {
        if(!start)start=now;
        if(now-start<1000000)return;
        char line[440];
        snprintf(line,sizeof(line),
            "[VideoStats] us=%llu submit=%llu watchUs=%llu frame=%llu/%llu promote=%llu/%llu describe=%llu/%llu keyed=%llu/%llu drain=%llu/%llu download=%llu/%llu raw=%llu wire=%llu",
            now-start,submits,watch,calls[vdv::frame],rpc[vdv::frame],
            calls[vdv::promote],rpc[vdv::promote],calls[vdv::describe],rpc[vdv::describe],
            calls[vdv::acquire]+calls[vdv::release],rpc[vdv::acquire]+rpc[vdv::release],
            calls[vdv::drain],rpc[vdv::drain],waits,download,raw.exchange(0),wire.exchange(0));
        icdDbg(line);
        for(unsigned i=0;i<11;i++)rpc[i]=calls[i]=0;
        start=now;watch=submits=download=waits=0;
    }
};
VideoTimes vt;
}
bool IcdState::receiveDownload(const uint8_t* packet, size_t size) {
    BridgeDownload d{};
    memcpy(&d,packet,sizeof(d));
    const uint64_t bytes=uint64_t(d.widthBytes)*d.height;
    if (!bytes || bytes>(videoEnabled?20:12)*1024u*1024u || d.pitch<d.widthBytes || d.height>16384) return false;
    if(videoEnabled){vt.raw+=bytes;vt.wire+=size;}
    const uint64_t span=uint64_t(d.pitch)*(d.height-1)+d.widthBytes;
    std::lock_guard<std::timed_mutex> lock(mappedMutex);
    auto m=memoryShadows.find(d.memory);
    if (m==memoryShadows.end() || !m->second.ptr || d.offset>m->second.size || span>m->second.size-d.offset) return false;
    auto dest=static_cast<char*>(m->second.ptr)+d.offset;
    std::vector<char> packed;
    if (d.widthBytes!=d.pitch) packed.resize(size_t(bytes));
    if (LZ4_decompress_safe((const char*)packet+sizeof(d),packed.empty()?dest:packed.data(),
                            int(size-sizeof(d)),int(bytes))!=int(bytes)) return false;
    if (!packed.empty()) {
        for (uint32_t y=0;y<d.height;y++)
            memcpy(dest+size_t(y)*d.pitch,packed.data()+size_t(y)*d.widthBytes,d.widthBytes);
    } else {
        // Avoid sending these same pixels back on the next dirty-page flush.
        // Leave partial pages alone because another allocation can share them.
        uintptr_t first=(uintptr_t(dest)+4095)&~uintptr_t(4095);
        uintptr_t last=uintptr_t(dest+bytes)&~uintptr_t(4095);
        if (last>first) ResetWriteWatch(reinterpret_cast<void*>(first),last-first);
    }
    return true;
}

void IcdState::recvLoop() {
    // 1080p incompressible BGRA can approach the full LZ4 bound.
    const size_t RECV_BUF_SIZE = (videoEnabled?32:16) * 1024 * 1024;
    std::vector<uint8_t> recvBuf(RECV_BUF_SIZE);

    while (recvRunning_) {
        size_t n = transport.recv(recvBuf.data(), RECV_BUF_SIZE);
        if (n == 0) {
            triggerDeviceLost("recv returned 0 (host disconnected)");
            break;
        }

        size_t prefix=0;
        while (n-prefix>=8 && !memcmp(recvBuf.data()+prefix,&BridgeDownload::tag,4)) {
            uint32_t len=0;
            memcpy(&len,recvBuf.data()+prefix+4,4);
            if (len<=sizeof(BridgeDownload) || len>n-prefix-8 ||
                memcmp(recvBuf.data()+prefix+8,&BridgeDownload::tag,4) ||
                !receiveDownload(recvBuf.data()+prefix+8,len)) {
                triggerDeviceLost("invalid staging download");
                return;
            }
            prefix+=8+len;
        }
        if (prefix) {
            n-=prefix;
            if (n<28) { triggerDeviceLost("missing staging acknowledgement"); return; }
            memmove(recvBuf.data(),recvBuf.data()+prefix,n);
        }
        if(n==sizeof(vdv::Result) && !memcmp(recvBuf.data(),&vdv::reply,4)){
            std::lock_guard<std::mutex> lock(allocMutex_);
            memcpy(&videoReply_,recvBuf.data(),sizeof(videoReply_));
            allocCV_.notify_one();
            continue;
        }
        // Pure queries aren't command batches. Never pop a pending present for one.
        if (n == sizeof(bridge::ImageReply) &&
            memcmp(recvBuf.data(), &bridge::queryImage, sizeof(bridge::queryImage)) == 0) {
            std::lock_guard<std::mutex> lock(allocMutex_);
            memcpy(&imageReply_, recvBuf.data(), sizeof(imageReply_));
            allocCV_.notify_one();
            continue;
        }

        // Determine response type from the ordered queue
        bool isPresent = true;
        uint32_t batchSeqId = 0;
        uint64_t batchSendTs = 0, firstSet = 0;
        {
            std::lock_guard<std::mutex> lock(pendingQueueMutex_);
            if (!pendingResponseQueue_.empty()) {
                auto& front = pendingResponseQueue_.front();
                isPresent = front.isPresent;
                batchSeqId = front.seqId;
                batchSendTs = front.sendTimestampUs;
                firstSet = front.firstSet;
                pendingResponseQueue_.pop();
            }
        }
        uint64_t tRecv = rtNowUs();
        // Track round-trip time for DIAG (always on, not just VBOXGPU_TIMING)
        if (batchSendTs > 0)
            g_icd.lastRoundTripUs_.store(tRecv - batchSendTs, std::memory_order_relaxed);
#if VBOXGPU_TIMING
        RT_LOG(batchSeqId, "T7", "recv %zu bytes, wait=%.2fms",
               n, (tRecv - batchSendTs) / 1000.0);
#endif

        // Parse imageIndex
        uint32_t imageIndex = 0;
        if (n >= 4) memcpy(&imageIndex, recvBuf.data(), 4);

        // Parse frame: [imageIndex(4)][w(4)][h(4)][compressedSize(4)][LZ4 data...]
        uint32_t compressedSz = 0;
        if (n >= 16) {
            uint32_t w, h;
            memcpy(&w,            recvBuf.data() + 4,  4);
            memcpy(&h,            recvBuf.data() + 8,  4);
            memcpy(&compressedSz, recvBuf.data() + 12, 4);
            if (compressedSz > 0 && compressedSz <= n - 16) {
                if (!w || !h || uint64_t(w) * h > (64u * 1024u * 1024u / 4)) {
                    triggerDeviceLost("invalid readback extent");
                    break;
                }
                uint32_t rawSize = w * h * 4;
                // LZ4 writes the complete image. Reuse the receive thread's buffer
                // instead of allocating and zeroing another 3.5 MiB at 720p.
#ifdef VBOXGPU_DEBUG_SCREENSHOTS
                std::lock_guard<std::mutex> lockPixels(screenshotMutex);
                frameValid = false; // Do not publish old dimensions after a failed decode.
#endif
                auto& pixels = framePixels;
                pixels.resize(rawSize);
                uint64_t tDecompStart = rtNowUs();
                int dec = LZ4_decompress_safe(
                    reinterpret_cast<const char*>(recvBuf.data() + 16),
                    reinterpret_cast<char*>(pixels.data()),
                    compressedSz, rawSize);
                if (dec != (int)rawSize) {
                    triggerDeviceLost("compressed frame does not match advertised extent");
                    break;
                } else {
                    g_icd.lastDecompressUs_.store(rtNowUs() - tDecompStart, std::memory_order_relaxed);
#if VBOXGPU_TIMING
                    RT_LOG(batchSeqId, "T8", "decompress %.2fms (%u->%u)",
                           g_icd.lastDecompressUs_.load(std::memory_order_relaxed) / 1000.0,
                           compressedSz, rawSize);
#endif
                    static const bool sampleFrames = getenv("VBOXGPU_CHECK_FRAMES") != nullptr;
                    if (sampleFrames && w && h) {
                        std::lock_guard<std::mutex> guard(sampleMutex);
                        ++sample[0];
                        sample[1] = w; sample[2] = h;
                        memcpy(sample + 3, pixels.data(), 4);
                        memcpy(sample + 4, pixels.data() + 4 * (w * (h/2) + w/2), 4);
                    }
                    frameWidth = w;
                    frameHeight = h;
                    frameValid = true;
                    HWND target = presentHwnd.load();
#ifndef VBOXGPU_DEBUG_SCREENSHOTS
                    // Offscreen services and adapter probes never need a GUI worker.
                    if (target && !paintReady && videoWindowsEnabled) {
                        paintReady = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                        if (paintReady) {
                            try { paintThread = std::thread([this]{ paintLoop(); }); }
                            catch (const std::system_error&) {
                                CloseHandle(paintReady);
                                paintReady = nullptr;
                            }
                        }
                    }
#endif
                    if (target && paintReady) {
                        // One replaceable complete frame, never a queue of old UI frames.
                        std::lock_guard<std::mutex> lock(paintMutex);
                        pendingPixels.swap(framePixels);
                        pendingWidth = w;
                        pendingHeight = h;
                        pendingWindow = target;
                        SetEvent(paintReady);
                    } else if (target) {
                        blitFrameToWindow(target, framePixels, w, h);
                    }
#if VBOXGPU_TIMING
                    RT_LOG(batchSeqId, "T9", "roundtrip=%.2fms",
                           (rtNowUs() - batchSendTs) / 1000.0);
#endif
                }
            }
        }

        // Parse BDA results suffix: [bdaCount(4)][{bufId(8),addr(8)}*N]
        size_t bdaOff = 16 + compressedSz;
        uint32_t bdaCount = 0;
        if (n >= bdaOff + 4) {
            memcpy(&bdaCount, recvBuf.data() + bdaOff, 4);
            if (bdaCount > 0) {
                std::lock_guard<std::mutex> lock(bdaMutex_);
                for (uint32_t i = 0; i < bdaCount && bdaOff + 4 + (i + 1) * 16 <= n; i++) {
                    uint64_t rBufId = 0, rAddr = 0;
                    memcpy(&rBufId, recvBuf.data() + bdaOff + 4 + i * 16,     8);
                    memcpy(&rAddr,  recvBuf.data() + bdaOff + 4 + i * 16 + 8, 8);
                    bdaCache[rBufId] = rAddr;
                }
                bdaCV_.notify_all();
            }
        }

#if VBOXGPU_TIMING
        // Parse timing suffix: batch(20) + frame(28) = 48 bytes
        size_t timingOff = bdaOff + 4 + bdaCount * 16;
        if (n >= timingOff + 48) {
            // Batch timing
            uint64_t hostRecvUs = 0, hostSendUs = 0;
            memcpy(&hostRecvUs, recvBuf.data() + timingOff + 4,  8);
            memcpy(&hostSendUs, recvBuf.data() + timingOff + 12, 8);
            double hostMs = (hostSendUs - hostRecvUs) / 1000.0;
            double netMs = (rtNowUs() - batchSendTs) / 1000.0 - hostMs;
            RT_LOG(batchSeqId, "NET", "host=%.2fms net=%.2fms", hostMs, netMs);

            // Frame timing: end-to-end pipeline latency
            uint32_t ftFrameId = 0;
            uint64_t ftPresentUs = 0, ftReadbackUs = 0, ftCompressUs = 0;
            memcpy(&ftFrameId,    recvBuf.data() + timingOff + 20, 4);
            memcpy(&ftPresentUs,  recvBuf.data() + timingOff + 24, 8);
            memcpy(&ftReadbackUs, recvBuf.data() + timingOff + 32, 8);
            memcpy(&ftCompressUs, recvBuf.data() + timingOff + 40, 8);
            if (ftFrameId > 0 && ftPresentUs > 0) {
                // All host timestamps are relative to host process start.
                // We can compute host-side durations, but not cross-machine absolute.
                // Use hostSendUs - ftPresentUs as the host pipeline age.
                double hostPipeMs = (hostSendUs - ftPresentUs) / 1000.0;
                double readbackMs = (ftReadbackUs - ftPresentUs) / 1000.0;
                double compressMs = (ftCompressUs - ftReadbackUs) / 1000.0;
                double sendMs = (hostSendUs - ftCompressUs) / 1000.0;
                // Guest-side: recv + decompress + blit already logged as T7/T8/T9
                // Estimate total pipeline: host_pipe + net_one_way + guest_decomp_blit
                // net_one_way ≈ netMs/2 (rough, symmetric assumption)
                RT_LOG(ftFrameId, "FT",
                       "pipeline: readback=%.2f compress=%.2f send=%.2f host_total=%.2fms",
                       readbackMs, compressMs, sendMs, hostPipeMs);
            }
        }
#endif

        // (R5) Trailer: [magic 'EROR'(4)][int32 errCode(4)]. Present on hosts
        // with R5 support. If errCode != 0, host has hit a fatal VkResult and
        // we should trip device-lost immediately rather than wait for socket
        // close (which may be many seconds later). Magic disambiguates from
        // older host versions whose trailing bytes are random timing data.
        if (n >= 8) {
            uint32_t mag = 0;
            int32_t  err = 0;
            memcpy(&mag, recvBuf.data() + n - 8, 4);
            memcpy(&err, recvBuf.data() + n - 4, 4);
            if (mag == 0x524F5245u /* 'EROR' */ && err < 0) {
                char buf[128];
                snprintf(buf, sizeof(buf),
                    "host reported fatal VkResult=%d (R5 trailer)", (int)err);
                triggerDeviceLost(buf);
            }
        }

        if (firstSet) {
            bridge::Allocation reply{};
            const size_t suffix = 8 + sizeof(reply);
            uint32_t trailer = 0;
            if (n >= suffix) {
                memcpy(&trailer, recvBuf.data() + n - 8, 4);
                memcpy(&reply, recvBuf.data() + n - suffix, sizeof(reply));
            }
            if (trailer != 0x524F5245u || reply.magic != bridge::alloc ||
                reply.firstSet != firstSet || reply.result == VK_ERROR_DEVICE_LOST) {
                triggerDeviceLost("invalid or lost descriptor allocation response");
                break;
            }
            std::lock_guard<std::mutex> lock(allocMutex_);
            allocReply_ = reply;
            allocCV_.notify_one();
        }

        {
            std::lock_guard<std::mutex> lock(downloadMutex_);
            completedDownloadSeq_ = batchSeqId;
            downloadCV_.notify_one();
        }

        // Signal the appropriate waiter
        if (isPresent) {
            std::lock_guard<std::mutex> lock(acquireMutex_);
            currentImageIndex = imageIndex;
            imageIndexReady_ = true;
            acquireCV_.notify_one();
        } else {
            // BDA query response: bdaCV_ already notified above if results present
        }
    }
}

uint64_t IcdState::syncGetBufferDeviceAddress(uint64_t bufferId) {
    // Fast path: cache hit (auto-BDA from BindBufferMemory response)
    {
        std::lock_guard<std::mutex> lock(bdaMutex_);
        auto it = bdaCache.find(bufferId);
        if (it != bdaCache.end()) return it->second;
    }

    // Both bind paths flush BDA buffers before the address query.
    // Host auto-BDA generates the address in the response.
    // Just wait for the recv thread to deliver it.
    uint64_t result = 0;
    {
        std::unique_lock<std::mutex> lock(bdaMutex_);
        // Large texture uploads can take several seconds through VirtualBox NAT.
        bool got = bdaCV_.wait_for(lock, std::chrono::seconds(10),
            [this, bufferId]{
                return deviceLost_.load() || bdaCache.count(bufferId) > 0;
            });
        if (!got || deviceLost_.load()) {
            // unlock before triggering to avoid lock-order with notify path
            lock.unlock();
            triggerDeviceLost(("BDA query timeout or disconnect for buffer " + std::to_string(bufferId)).c_str());
            return 0;
        }
        auto it = bdaCache.find(bufferId);
        if (it != bdaCache.end()) result = it->second;
    }
    return result;
}

void IcdState::paintLoop() {
    std::vector<uint8_t> pixels;
    while (recvRunning_) {
        if (WaitForSingleObject(paintReady, INFINITE) != WAIT_OBJECT_0 || !recvRunning_) break;
        // Keep the final paused frame even if it arrived before the next tick.
        auto due = lastBlitTime + std::chrono::milliseconds(8);
        if (std::chrono::steady_clock::now() < due) std::this_thread::sleep_until(due);
        std::unique_lock<std::mutex> lock(paintMutex);
        if (!pendingWindow || !recvRunning_) continue;
        HWND target = pendingWindow;
        pendingWindow = nullptr;
        pixels.swap(pendingPixels);
        const auto w = pendingWidth, h = pendingHeight;
        lock.unlock();
        DWORD pid = 0;
        if (target != presentHwnd.load() || !IsWindowVisible(target) ||
            !GetWindowThreadProcessId(target, &pid) || pid != GetCurrentProcessId()) continue;
        blitFrameToWindow(target, pixels, w, h);
    }
}

void IcdState::blitFrameToWindow(HWND target, const std::vector<uint8_t>& pixels,
                                 uint32_t width, uint32_t height) {
    // Cap GDI blits (~60 Hz TCP or ~120 Hz bulk) to avoid saturation when
    // host renders 1000+ FPS via async LZ4. Game loop stays fast; only
    // display output is capped.
    auto now = std::chrono::steady_clock::now();
    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                         now - lastBlitTime).count();
    static const bool measure = getenv("VBOXGPU_BLIT_STATS") != nullptr;
    static const int interval = getenv("VBOXGPU_BULK_DIR") ? 8 : BLIT_INTERVAL_MS;
    if (!paintReady && elapsedMs < interval) return;
    lastBlitTime = now;

    HDC hdc = GetDC(target);
    if (!hdc) return;

    // BITMAPINFO for top-down BGRA (negative height = top-down)
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(width);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(height); // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    // Get client rect for potential stretching
    RECT rc;
    GetClientRect(target, &rc);
    int dstW = rc.right - rc.left;
    int dstH = rc.bottom - rc.top;

    int rows;
    if (dstW == (int)width && dstH == (int)height) {
        // Exact match: fast path
        rows = SetDIBitsToDevice(hdc, 0, 0, width, height,
                          0, 0, 0, height,
                          pixels.data(), &bmi, DIB_RGB_COLORS);
    } else {
        // Stretch to fit
        SetStretchBltMode(hdc, COLORONCOLOR);
        rows = StretchDIBits(hdc, 0, 0, dstW, dstH,
                      0, 0, width, height,
                      pixels.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);
    }

    ReleaseDC(target, hdc);
    if (measure && rows > 0) {
        LARGE_INTEGER counter;
        QueryPerformanceCounter(&counter);
        char line[120];
        snprintf(line, sizeof(line), "[Blit] us=%llu cost=%llu qpc=%lld", (unsigned long long)rtNowUs(),
            (unsigned long long)std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - now).count(), counter.QuadPart);
        icdDbg(line);
    }
}

// =============================================================
// Vulkan function implementations
// =============================================================

// --- Instance ---
static VkResult VKAPI_CALL icd_vkCreateInstance(
    const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance* pInstance)
{
    icdDbg("vkCreateInstance: enter");
    // DXVK chooses driver workarounds before vkCreateDevice.
    static std::mutex initMutex;
    std::lock_guard<std::mutex> guard(initMutex);
    if (!g_icd.connected) {
        g_icd.initDefaults();
        const char* host = getenv("VBOX_GPU_HOST");
        const char* port = getenv("VBOX_GPU_PORT");
        if (!g_icd.connectToHost(host ? host : "127.0.0.1",
                                port ? (uint16_t)atoi(port) : DEFAULT_PORT))
            return VK_ERROR_INITIALIZATION_FAILED;
    }
    uint64_t id = g_icd.handles.alloc();
    *pInstance = reinterpret_cast<VkInstance>(makeDispatchable(id));
    icdDbg("vkCreateInstance: done");
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks*) {
    icdDbg("[ICD] DestroyInstance");
    if (instance) delete reinterpret_cast<DispatchableHandle*>(instance);
}

static VkResult VKAPI_CALL icd_vkEnumeratePhysicalDevices(
    VkInstance, uint32_t* pCount, VkPhysicalDevice* pDevices)
{
    fprintf(stderr, "[ICD] vkEnumeratePhysicalDevices: pDevices=%p count=%u\n",
            (void*)pDevices, pCount ? *pCount : 0);
    fflush(stderr);
    if (!pDevices) { *pCount = 1; return VK_SUCCESS; }
    if (*pCount < 1) { *pCount = 1; return VK_INCOMPLETE; }
    static DispatchableHandle physDev = { nullptr, 1 };
    pDevices[0] = reinterpret_cast<VkPhysicalDevice>(&physDev);
    *pCount = 1;
    return VK_SUCCESS;
}

// --- Physical device queries ---
static void VKAPI_CALL icd_vkGetPhysicalDeviceProperties(VkPhysicalDevice, VkPhysicalDeviceProperties* p) {
    fprintf(stderr, "[ICD] vkGetPhysicalDeviceProperties\n"); fflush(stderr);
    *p = g_icd.physDeviceProps;
}

static void VKAPI_CALL icd_vkGetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2* p) {
    fprintf(stderr, "[ICD] vkGetPhysicalDeviceProperties2\n"); fflush(stderr);
    icd_vkGetPhysicalDeviceProperties(pd, &p->properties);
    // Carefully fill only the fields DXVK absolutely needs — leave everything else zero.
    VkBaseOutStructure* next = reinterpret_cast<VkBaseOutStructure*>(p->pNext);
    while (next) {
        switch (next->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES: {
            auto* p11 = reinterpret_cast<VkPhysicalDeviceVulkan11Properties*>(next);
            p11->subgroupSize = 32;
            p11->subgroupSupportedStages = VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT;
            p11->subgroupSupportedOperations = 0xFF; // all basic ops
            p11->subgroupQuadOperationsInAllStages = VK_TRUE;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES: {
            auto* p12 = reinterpret_cast<VkPhysicalDeviceVulkan12Properties*>(next);
            p12->driverID = g_icd.remoteDriverId;
            strncpy(p12->driverName, "VBox GPU Bridge", VK_MAX_DRIVER_NAME_SIZE);
            p12->maxTimelineSemaphoreValueDifference = UINT64_MAX;
            p12->maxUpdateAfterBindDescriptorsInAllPools = 1048576;
            p12->maxPerStageDescriptorUpdateAfterBindSamplers = 1048576;
            p12->maxPerStageDescriptorUpdateAfterBindUniformBuffers = 15;
            p12->maxPerStageDescriptorUpdateAfterBindStorageBuffers = 1048576;
            p12->maxPerStageDescriptorUpdateAfterBindSampledImages = 1048576;
            p12->maxPerStageDescriptorUpdateAfterBindStorageImages = 1048576;
            p12->maxPerStageDescriptorUpdateAfterBindInputAttachments = 1048576;
            p12->maxPerStageUpdateAfterBindResources = 1048576;
            p12->maxDescriptorSetUpdateAfterBindSamplers = 1048576;
            p12->maxDescriptorSetUpdateAfterBindUniformBuffers = 90;
            p12->maxDescriptorSetUpdateAfterBindStorageBuffers = 1048576;
            p12->maxDescriptorSetUpdateAfterBindSampledImages = 1048576;
            p12->maxDescriptorSetUpdateAfterBindStorageImages = 1048576;
            p12->maxDescriptorSetUpdateAfterBindInputAttachments = 256;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES: {
            auto* p13 = reinterpret_cast<VkPhysicalDeviceVulkan13Properties*>(next);
            p13->minSubgroupSize = 32;
            p13->maxSubgroupSize = 32;
            p13->maxComputeWorkgroupSubgroups = 32;
            p13->maxInlineUniformBlockSize = 256;
            p13->maxPerStageDescriptorInlineUniformBlocks = 4;
            p13->maxDescriptorSetInlineUniformBlocks = 4;
            p13->maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks = 4;
            p13->maxDescriptorSetUpdateAfterBindInlineUniformBlocks = 4;
            p13->maxInlineUniformTotalSize = 4096;
            p13->maxBufferSize = 2ull * 1024 * 1024 * 1024;
            break;
        }
        default:
            // Leave unknown pNext structs untouched (zero-initialized by DXVK)
            break;
        }
        next = next->pNext;
    }
    fprintf(stderr, "[ICD] vkGetPhysicalDeviceProperties2 DONE\n"); fflush(stderr);
}

static void VKAPI_CALL icd_vkGetPhysicalDeviceFeatures(VkPhysicalDevice, VkPhysicalDeviceFeatures* p) {
    *p = g_icd.physDeviceFeatures;
}

static void VKAPI_CALL icd_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* p) {
    fprintf(stderr, "[ICD] vkGetPhysicalDeviceFeatures2\n"); fflush(stderr);
    icd_vkGetPhysicalDeviceFeatures(pd, &p->features);
    // Walk pNext and enable all boolean features in known structs
    VkBaseOutStructure* next = reinterpret_cast<VkBaseOutStructure*>(p->pNext);
    while (next) {
        // Set all VkBool32 fields to VK_TRUE for feature structs.
        // Feature structs have sType + pNext + VkBool32 fields.
        // We memset the fields after the header to VK_TRUE.
        // Enable all boolean features for known feature structs.
        // CAREFUL: only fill fields we know exist — don't overwrite past struct end.
        VkBool32* bools = reinterpret_cast<VkBool32*>(
            reinterpret_cast<uint8_t*>(next) + sizeof(VkBaseOutStructure));

        // Map sType → number of VkBool32 fields after the header
        size_t numBools = 0;
        // Use compile-time sizeof to determine exact bool count per struct.
        // All feature structs: { sType(4) + pad(4) + pNext(8) + VkBool32 fields... }
        // Use compile-time sizeof for exact VkBool32 count — prevents pNext corruption
        #define FB(stype, ctype) case stype: \
            numBools = (sizeof(ctype) - sizeof(VkBaseOutStructure)) / sizeof(VkBool32); \
            fprintf(stderr, "[ICD]   features2 sType=%u → %zu bools\n", (unsigned)stype, numBools); \
            break
        switch (next->sType) {
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, VkPhysicalDeviceVulkan11Features);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, VkPhysicalDeviceVulkan12Features);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, VkPhysicalDeviceVulkan13Features);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES, VkPhysicalDeviceShaderDrawParametersFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES, VkPhysicalDeviceDescriptorIndexingFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES, VkPhysicalDeviceHostQueryResetFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, VkPhysicalDeviceTimelineSemaphoreFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, VkPhysicalDeviceBufferDeviceAddressFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, VkPhysicalDeviceDynamicRenderingFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR, VkPhysicalDeviceSynchronization2Features);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES, VkPhysicalDeviceMaintenance4Features);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES, VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES, VkPhysicalDevicePrivateDataFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES, VkPhysicalDevicePipelineCreationCacheControlFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES, VkPhysicalDeviceInlineUniformBlockFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES, VkPhysicalDeviceSubgroupSizeControlFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES, VkPhysicalDeviceImageRobustnessFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES, VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT, VkPhysicalDeviceTransformFeedbackFeaturesEXT);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT, VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, VkPhysicalDeviceRobustness2FeaturesEXT);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, VkPhysicalDeviceDepthClipEnableFeaturesEXT);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, VkPhysicalDeviceCustomBorderColorFeaturesEXT);
        // These may not exist in older Vulkan SDKs — guard with #ifdef
        #ifdef VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT, VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT);
        #endif
        #ifdef VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT, VkPhysicalDeviceExtendedDynamicState3FeaturesEXT);
        #endif
        #ifdef VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT, VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT);
        #endif
        #ifdef VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT);
        #endif
        #ifdef VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT, VkPhysicalDeviceDepthBiasControlFeaturesEXT);
        #endif
        #ifdef VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT, VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT);
        #endif
        #ifdef VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT, VkPhysicalDeviceLineRasterizationFeaturesEXT);
        #endif
        #ifdef VK_EXT_MESH_SHADER_EXTENSION_NAME
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT, VkPhysicalDeviceMeshShaderFeaturesEXT);
        #endif
        #ifdef VK_EXT_MULTI_DRAW_EXTENSION_NAME
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_FEATURES_EXT, VkPhysicalDeviceMultiDrawFeaturesEXT);
        #endif
        #ifdef VK_EXT_NON_SEAMLESS_CUBE_MAP_EXTENSION_NAME
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT, VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT);
        #endif
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT, VkPhysicalDeviceExtendedDynamicStateFeaturesEXT);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT, VkPhysicalDeviceExtendedDynamicState2FeaturesEXT);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES, VkPhysicalDeviceScalarBlockLayoutFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES, VkPhysicalDeviceUniformBufferStandardLayoutFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES, VkPhysicalDeviceVulkanMemoryModelFeatures);
        FB(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_FILTER_MINMAX_PROPERTIES, VkPhysicalDeviceSamplerFilterMinmaxProperties);
        default:
            // Unknown extension feature struct — most have 1 bool field.
            // Safe: 1 VkBool32 (4 bytes) can't reach pNext at offset 8.
            numBools = 1;
            break;
        }
        #undef FB
        for (size_t i = 0; i < numBools; i++) bools[i] = VK_TRUE;
        // BDA (bufferDeviceAddress) is now forwarded: ICD queries host for real GPU addresses.
        // CaptureReplay and MultiDevice are not supported — disable them.
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES) {
            bools[1] = VK_FALSE; // bufferDeviceAddressCaptureReplay
            bools[2] = VK_FALSE; // bufferDeviceAddressMultiDevice
        }
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            if (numBools >= 47) {
                bools[39] = VK_FALSE; // bufferDeviceAddressCaptureReplay
                bools[40] = VK_FALSE; // bufferDeviceAddressMultiDevice
            }
        }
        // Note: hostImageCopy feature kept TRUE (DXVK requires it for Vulkan 1.4).
        // The actual vkCopyMemoryToImage functions return nullptr via nullPrefixes,
        // forcing DXVK to fallback to CmdCopyBufferToImage at runtime.

        // --- Disable dangerous features in pNext structs (matching physDeviceFeatures) ---
        // These must be consistent with the base VkPhysicalDeviceFeatures we report.
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) {
            auto* f = reinterpret_cast<VkPhysicalDeviceVulkan11Features*>(next);
            // shaderDrawParameters: keep TRUE (DXVK needs it)
            fprintf(stderr, "[ICD]   vk11.shaderDrawParameters=%d\n", (int)f->shaderDrawParameters);
            fflush(stderr);
        }
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            auto* f = reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(next);
            // Vk12 has shaderFloat16/shaderInt8 etc — keep those TRUE.
            // But disable shaderOutputLayer if geometry shader is off
            // (shaderOutputLayer requires geometry shader or mesh shader).
            // Actually Vk12 doesn't duplicate geometry/tessellation flags, so nothing extra here.
            (void)f;
        }

        // VkPhysicalDeviceMeshShaderFeaturesEXT: disable if we report no GS
        // (mesh shader is an alternative pipeline, not currently supported)
        #ifdef VK_EXT_MESH_SHADER_EXTENSION_NAME
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT) {
            auto* f = reinterpret_cast<VkPhysicalDeviceMeshShaderFeaturesEXT*>(next);
            f->taskShader = VK_FALSE;
            f->meshShader = VK_FALSE;
            f->multiviewMeshShader = VK_FALSE;
            f->primitiveFragmentShadingRateMeshShader = VK_FALSE;
            f->meshShaderQueries = VK_FALSE;
        }
        #endif

        next = next->pNext;
    }
    fprintf(stderr, "[ICD] vkGetPhysicalDeviceFeatures2 DONE\n"); fflush(stderr);
}

static void VKAPI_CALL icd_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* p) {
    fprintf(stderr, "[ICD] vkGetPhysicalDeviceMemoryProperties\n"); fflush(stderr);
    *p = g_icd.memProps;
}

static void VKAPI_CALL icd_vkGetPhysicalDeviceMemoryProperties2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2* p) {
    fprintf(stderr, "[ICD] vkGetPhysicalDeviceMemoryProperties2\n"); fflush(stderr);
    icd_vkGetPhysicalDeviceMemoryProperties(pd, &p->memoryProperties);
    // Handle pNext: VkPhysicalDeviceMemoryBudgetPropertiesEXT
    VkBaseOutStructure* next = reinterpret_cast<VkBaseOutStructure*>(p->pNext);
    while (next) {
        fprintf(stderr, "[ICD]   memprops2 pNext sType=%u\n", next->sType); fflush(stderr);
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) {
            auto* budget = reinterpret_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT*>(next);
            budget->heapBudget[0] = 4ull * 1024 * 1024 * 1024;
            budget->heapUsage[0] = 0;
            budget->heapBudget[1] = 8ull * 1024 * 1024 * 1024;
            budget->heapUsage[1] = 0;
        }
        next = next->pNext;
    }
    fprintf(stderr, "[ICD] vkGetPhysicalDeviceMemoryProperties2 DONE\n"); fflush(stderr);
}

static void VKAPI_CALL icd_vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice, uint32_t* pCount, VkQueueFamilyProperties* p)
{
    if (!p) { *pCount = (uint32_t)g_icd.queueFamilies.size(); return; }
    uint32_t n = (uint32_t)g_icd.queueFamilies.size();
    if (*pCount < n) n = *pCount;
    memcpy(p, g_icd.queueFamilies.data(), n * sizeof(VkQueueFamilyProperties));
    *pCount = n;
}

static void VKAPI_CALL icd_vkGetPhysicalDeviceQueueFamilyProperties2(
    VkPhysicalDevice, uint32_t* pCount, VkQueueFamilyProperties2* p)
{
    if (!p) { *pCount = (uint32_t)g_icd.queueFamilies.size(); return; }
    uint32_t n = (uint32_t)g_icd.queueFamilies.size();
    if (*pCount < n) n = *pCount;
    for (uint32_t i = 0; i < n; i++)
        p[i].queueFamilyProperties = g_icd.queueFamilies[i];
    *pCount = n;
}

static VkResult VKAPI_CALL icd_vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice, const char*, uint32_t* pCount, VkExtensionProperties* p)
{
    if (!p) { *pCount = (uint32_t)g_icd.deviceExtensions.size(); return VK_SUCCESS; }
    uint32_t n = (uint32_t)g_icd.deviceExtensions.size();
    if (*pCount < n) { memcpy(p, g_icd.deviceExtensions.data(), *pCount * sizeof(VkExtensionProperties)); return VK_INCOMPLETE; }
    memcpy(p, g_icd.deviceExtensions.data(), n * sizeof(VkExtensionProperties));
    *pCount = n;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkEnumerateInstanceExtensionProperties(
    const char*, uint32_t* pCount, VkExtensionProperties* p)
{
    // Report surface extensions
    static VkExtensionProperties exts[] = {
        { VK_KHR_SURFACE_EXTENSION_NAME, 1 },
        { VK_KHR_WIN32_SURFACE_EXTENSION_NAME, 1 },
    };
    if (!p) { *pCount = 2; return VK_SUCCESS; }
    uint32_t n = (*pCount < 2) ? *pCount : 2;
    memcpy(p, exts, n * sizeof(VkExtensionProperties));
    *pCount = n;
    return (n < 2) ? VK_INCOMPLETE : VK_SUCCESS;
}

static void VKAPI_CALL icd_vkGetPhysicalDeviceFormatProperties(
    VkPhysicalDevice, VkFormat format, VkFormatProperties* p)
{
    // A1B5G5R5: NOT blocked. Blocking forces DXVK to R8_UNORM fallback which
    // breaks the video CBI path (inline CBI with wrong bpp → black video).
    if (format >= VK_FORMAT_D16_UNORM && format <= VK_FORMAT_D32_SFLOAT_S8_UINT) {
        *p = g_icd.depthFormats[format - VK_FORMAT_D16_UNORM];
        return;
    }
    VkFormatFeatureFlags optBits =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
        VK_FORMAT_FEATURE_BLIT_SRC_BIT |
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
        VK_FORMAT_FEATURE_BLIT_DST_BIT;
    p->linearTilingFeatures = optBits;
    p->optimalTilingFeatures = optBits;
    p->bufferFeatures = VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT | VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT;
}

static void VKAPI_CALL icd_vkGetPhysicalDeviceFormatProperties2(
    VkPhysicalDevice pd, VkFormat format, VkFormatProperties2* p)
{
    icd_vkGetPhysicalDeviceFormatProperties(pd, format, &p->formatProperties);
    // Fill VkFormatProperties3 in pNext (Vulkan 1.3) — DXVK uses this for format feature checks
    auto* base = reinterpret_cast<VkBaseOutStructure*>(p->pNext);
    while (base) {
        if (base->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) {
            // VkFormatProperties3: sType, pNext, linearTilingFeatures, optimalTilingFeatures, bufferFeatures (all VkFormatFeatureFlags2 = uint64)
            auto* fp3 = reinterpret_cast<VkFormatProperties3*>(base);
            fp3->linearTilingFeatures = (VkFormatFeatureFlags2)p->formatProperties.linearTilingFeatures;
            fp3->optimalTilingFeatures = (VkFormatFeatureFlags2)p->formatProperties.optimalTilingFeatures;
            fp3->bufferFeatures = (VkFormatFeatureFlags2)p->formatProperties.bufferFeatures;
            break;
        }
        base = base->pNext;
    }
}

// --- Surface ---
static HWND surfaceWindow(VkSurfaceKHR surface) {
    if (g_icd.videoWindowsEnabled) {
        std::lock_guard<std::mutex> lock(g_icd.windowMutex);
        auto it = g_icd.videoSurfaces.find(surface);
        if (it != g_icd.videoSurfaces.end()) return it->second;
    }
    return g_icd.presentHwnd.load();
}

static VkResult VKAPI_CALL icd_vkCreateWin32SurfaceKHR(
    VkInstance, const VkWin32SurfaceCreateInfoKHR* pInfo, const VkAllocationCallbacks*, VkSurfaceKHR* p)
{
    *p = (VkSurfaceKHR)g_icd.handles.alloc();
    if (pInfo && pInfo->hwnd) {
        if (g_icd.videoWindowsEnabled) {
            std::lock_guard<std::mutex> lock(g_icd.windowMutex);
            g_icd.videoSurfaces[*p] = pInfo->hwnd;
        } else g_icd.presentHwnd = pInfo->hwnd;
        if (pInfo->hwnd) g_icd.hasPresentedWindow_.store(true,std::memory_order_release);
    }
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroySurfaceKHR(VkInstance, VkSurfaceKHR surface, const VkAllocationCallbacks*) {
    if (g_icd.videoWindowsEnabled) {
        std::lock_guard<std::mutex> lock(g_icd.windowMutex);
        g_icd.videoSurfaces.erase(surface);
    }
}

static VkResult VKAPI_CALL icd_vkGetPhysicalDeviceSurfaceSupportKHR(
    VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32* p)
{
    *p = VK_TRUE;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* p)
{
    memset(p, 0, sizeof(*p));
    p->minImageCount = 2;
    p->maxImageCount = 8;

    // Resolve currentExtent. Priority:
    //   1. GetClientRect(presentHwnd) — actual game window size
    //   2. lastValidExtent_           — last non-zero result we returned
    //   3. swapchainExtent            — initialized default (800x600)
    //
    // Why fallbacks: when game initiates a device reset (DXVK unload→reload
    // vbox_vulkan.dll), the game window may briefly be in an in-between
    // state where GetClientRect returns 0x0 (window not yet visible /
    // minimized during reset). Returning {0,0} violates Vulkan spec
    // (minImageExtent={1,1}) and triggers DXVK to abandon device init →
    // game decides device-remove → another reset → DLL reload death loop.
    // Observed in UltraKill 1920x1080 → 800x600 resolution change repro.
    uint32_t rawW = 0, rawH = 0;
    if (HWND window = surfaceWindow(surface)) {
        RECT cr{};
        GetClientRect(window, &cr);
        rawW = (uint32_t)(cr.right - cr.left);
        rawH = (uint32_t)(cr.bottom - cr.top);
    }

    bool usedFallback = false;
    if (rawW != 0 && rawH != 0) {
        p->currentExtent = { rawW, rawH };
        // Cache for next caller in case window goes 0x0 transiently.
        g_icd.lastValidExtent_.store(((uint64_t)rawW << 32) | rawH,
                                     std::memory_order_release);
    } else {
        uint64_t cached = g_icd.lastValidExtent_.load(std::memory_order_acquire);
        if (cached != 0) {
            p->currentExtent = { (uint32_t)(cached >> 32),
                                 (uint32_t)(cached & 0xFFFFFFFF) };
        } else {
            p->currentExtent = g_icd.swapchainExtent;
        }
        usedFallback = true;
    }

    // Diagnostic: log on first call + whenever reported extent changes, or
    // whenever fallback fires (so reload-loop detection is visible).
    {
        static std::atomic<uint64_t> lastExtent{0};
        uint64_t cur = ((uint64_t)p->currentExtent.width << 32) | p->currentExtent.height;
        uint64_t prev = lastExtent.exchange(cur, std::memory_order_relaxed);
        if (prev != cur || usedFallback) {
            char buf[192];
            snprintf(buf, sizeof(buf),
                "[ICD] SurfaceCaps: extent=%ux%u (was %ux%u) raw=%ux%u%s tid=%u",
                p->currentExtent.width, p->currentExtent.height,
                (uint32_t)(prev >> 32), (uint32_t)(prev & 0xFFFFFFFF),
                rawW, rawH,
                usedFallback ? " FALLBACK" : "",
                GetCurrentThreadId());
            icdDbg(buf);
        }
    }
    p->minImageExtent = { 1, 1 };
    p->maxImageExtent = { 16384, 16384 };
    p->maxImageArrayLayers = 1;
    p->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    p->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    p->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    p->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkGetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, VkSurfaceFormatKHR* p)
{
    if (!p) { *pCount = (uint32_t)g_icd.surfaceFormats.size(); return VK_SUCCESS; }
    uint32_t n = (uint32_t)g_icd.surfaceFormats.size();
    if (*pCount < n) n = *pCount;
    memcpy(p, g_icd.surfaceFormats.data(), n * sizeof(VkSurfaceFormatKHR));
    *pCount = n;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkGetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, VkPresentModeKHR* p)
{
    if (!p) { *pCount = 1; return VK_SUCCESS; }
    p[0] = VK_PRESENT_MODE_FIFO_KHR;
    *pCount = 1;
    return VK_SUCCESS;
}

// --- Device ---
static VkResult VKAPI_CALL icd_vkCreateDevice(
    VkPhysicalDevice, const VkDeviceCreateInfo* pInfo, const VkAllocationCallbacks*, VkDevice* pDevice)
{
    ICD_TRACE("CreateDev");
    if (!g_icd.connected || g_icd.deviceLost_) return VK_ERROR_DEVICE_LOST;
    uint64_t id = g_icd.handles.alloc();
    *pDevice = reinterpret_cast<VkDevice>(makeDispatchable(id));
    icdDbg(("[ICD] vkCreateDevice: id=" + std::to_string(id) + " connected=" + std::to_string((int)g_icd.connected) + " ext=" + std::to_string(pInfo ? pInfo->enabledExtensionCount : 0)).c_str());
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks*) {
    ICD_TRACE("DestroyDev");
    // Don't stop recv thread or disconnect — DXUT may destroy and recreate devices.
    // The TCP connection is per-ICD-lifetime, not per-device.
    // Several logical devices share one host connection. A player may
    // replace its decoder while Flutter still uses its own descriptor sets.
    // Retire only leftover pools of this device, including cached batches.
    {
        ENC_LOCK;
        const auto owner = toId(device);
        auto& pools = g_icd.descriptorPoolOwners_;
        for (auto it = pools.begin(); it != pools.end();) {
            if (it->second != owner) {
                ++it;
                continue;
            }
            g_icd.batchPools.erase(it->first);
            g_icd.encoder.cmdDestroyDescriptorPool(1, it->first);
            it = pools.erase(it);
        }
        icdDbg(("[ICD] DestroyDevice id=" + std::to_string(owner) +
                " otherPools=" + std::to_string(pools.size())).c_str());
    }
    if (device) delete reinterpret_cast<DispatchableHandle*>(device);
}

static void VKAPI_CALL icd_vkGetDeviceQueue(VkDevice, uint32_t family, uint32_t idx, VkQueue* pQueue) {
    static DispatchableHandle queueHandle = { nullptr, 2 };
    *pQueue = reinterpret_cast<VkQueue>(&queueHandle);
    fprintf(stderr, "[ICD] vkGetDeviceQueue: family=%u idx=%u → %p\n", family, idx, (void*)*pQueue);
    fflush(stderr);
}

static void VKAPI_CALL icd_vkGetDeviceQueue2(VkDevice, const VkDeviceQueueInfo2* pInfo, VkQueue* pQueue) {
    static DispatchableHandle queueHandle2 = { nullptr, 2 };
    *pQueue = reinterpret_cast<VkQueue>(&queueHandle2);
    fprintf(stderr, "[ICD] vkGetDeviceQueue2: family=%u idx=%u → %p\n",
            pInfo ? pInfo->queueFamilyIndex : 0, pInfo ? pInfo->queueIndex : 0, (void*)*pQueue);
    fflush(stderr);
}

// Vulkan 1.2+ device functions DXVK needs
static VkResult VKAPI_CALL icd_vkBindBufferMemory2(VkDevice, uint32_t bindInfoCount, const VkBindBufferMemoryInfo* pBindInfos) {
    ICD_TRACE("BindBufMem2");
    if (!pBindInfos) return VK_SUCCESS;
    {
        std::lock_guard<std::mutex> lock(g_icd.bufferBindingsMutex_);
        for (uint32_t i = 0; i < bindInfoCount; i++) {
            g_icd.bufferBindings[(uint64_t)pBindInfos[i].buffer] = {
                (uint64_t)pBindInfos[i].memory,
                pBindInfos[i].memoryOffset
            };
        }
    }
    ENC_LOCK;
    bool needAddress = false;
    for (uint32_t i = 0; i < bindInfoCount; i++) {
        uint64_t id = (uint64_t)pBindInfos[i].buffer;
        g_icd.encoder.cmdBindBufferMemory(1, id,
            (uint64_t)pBindInfos[i].memory, pBindInfos[i].memoryOffset);
        needAddress |= g_icd.bdaNeedBuffers_.erase(id) != 0;
    }
    if (needAddress && !g_icd.sendBatchLocked(false)) return VK_ERROR_DEVICE_LOST;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkBindImageMemory2(VkDevice, uint32_t bindInfoCount, const VkBindImageMemoryInfo* pBindInfos) {
    ICD_TRACE("BindImgMem2");
    if (!pBindInfos) return VK_SUCCESS;
    for (uint32_t i = 0; i < bindInfoCount; i++) {
        g_icd.encoder.cmdBindImageMemory(1, (uint64_t)pBindInfos[i].image,
            (uint64_t)pBindInfos[i].memory, pBindInfos[i].memoryOffset);
    }
    return VK_SUCCESS;
}
static VkDeviceAddress VKAPI_CALL icd_vkGetBufferDeviceAddress(VkDevice, const VkBufferDeviceAddressInfo* pInfo) {
    ICD_TRACE("GetBufDevAddr");
    if (!pInfo || !pInfo->buffer) return 0;
    uint64_t bufferId = (uint64_t)pInfo->buffer;
    VkDeviceAddress addr = g_icd.syncGetBufferDeviceAddress(bufferId);
    // Emit RecordBDA once per buffer so replay can patch BDA values in WriteMemory payloads.
    if (addr != 0) {
        bool shouldEmit = false;
        {
            std::lock_guard<std::mutex> lk(g_icd.bdaMutex_);
            if (!g_icd.bdaRecorded_.count(bufferId)) {
                g_icd.bdaRecorded_.insert(bufferId);
                shouldEmit = true;
            }
        }
        if (shouldEmit) {
            ENC_LOCK;
            g_icd.encoder.cmdBridgeRecordBDA(bufferId, (uint64_t)addr);
        }
    }
    return addr;
}
static uint64_t VKAPI_CALL icd_vkGetBufferOpaqueCaptureAddress(VkDevice, const VkBufferDeviceAddressInfo*) { return 0; }
static uint64_t VKAPI_CALL icd_vkGetDeviceMemoryOpaqueCaptureAddress(VkDevice, const VkDeviceMemoryOpaqueCaptureAddressInfo*) { return 0; }
static VkResult VKAPI_CALL icd_vkGetSemaphoreCounterValue(VkDevice, VkSemaphore, uint64_t* p) {
    g_icd.wdCounters_[IcdState::WD_GET_SEM_CTR].fetch_add(1, std::memory_order_relaxed);
    *p = 0; return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkWaitSemaphores(VkDevice, const VkSemaphoreWaitInfo*, uint64_t) {
    g_icd.wdCounters_[IcdState::WD_WAIT_SEM].fetch_add(1, std::memory_order_relaxed);
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkSignalSemaphore(VkDevice, const VkSemaphoreSignalInfo*) {
    g_icd.wdCounters_[IcdState::WD_SIGNAL_SEM].fetch_add(1, std::memory_order_relaxed);
    return VK_SUCCESS;
}

// A tagged swapchain view retains its actual format, including sRGB.
static uint64_t resolveViewId(uint64_t viewId) {
    auto ivIt = g_icd.imageViewToImage.find(viewId);
    if (ivIt != g_icd.imageViewToImage.end() && (ivIt->second & 0xFFF00000) == 0xFFF00000)
        return viewId | (1ull << 63);
    return viewId;
}

// Vulkan 1.3 dynamic rendering
static void VKAPI_CALL icd_vkCmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo* pInfo) {
    ICD_TRACE("BeginRender");
    ENC_LOCK;
    if (!pInfo) return;

    // Diagnostic: log colorAttachmentCount for MRT detection
    {
        static int brLog = 0;
        if (brLog++ < 20) {
            char buf[128];
            snprintf(buf, sizeof(buf), "[ICD] BeginRendering: colorAttachmentCount=%u area=%ux%u",
                     pInfo->colorAttachmentCount, pInfo->renderArea.extent.width, pInfo->renderArea.extent.height);
            icdDbg(buf);
        }
    }

    // MRT path: use separate command to avoid changing existing wire format
    if (pInfo->colorAttachmentCount != 1 || !pInfo->pColorAttachments[0].imageView) {
        auto off = g_icd.encoder.w_.beginCommand(VN_CMD_BRIDGE_BeginRenderingMRT);
        g_icd.encoder.w_.writeU64(toId(cb));
        g_icd.encoder.w_.writeU32(pInfo->renderArea.offset.x);
        g_icd.encoder.w_.writeU32(pInfo->renderArea.offset.y);
        g_icd.encoder.w_.writeU32(pInfo->renderArea.extent.width);
        g_icd.encoder.w_.writeU32(pInfo->renderArea.extent.height);
        g_icd.encoder.w_.writeU32(pInfo->colorAttachmentCount);
        for (uint32_t i = 0; i < pInfo->colorAttachmentCount; i++) {
            const auto& att = pInfo->pColorAttachments[i];
            g_icd.encoder.w_.writeU64(att.imageView ? resolveViewId((uint64_t)att.imageView) : UINT64_MAX);
            g_icd.encoder.w_.writeU32(att.loadOp);
            g_icd.encoder.w_.writeU32(att.storeOp);
            g_icd.encoder.w_.writeF32(att.clearValue.color.float32[0]);
            g_icd.encoder.w_.writeF32(att.clearValue.color.float32[1]);
            g_icd.encoder.w_.writeF32(att.clearValue.color.float32[2]);
            g_icd.encoder.w_.writeF32(att.clearValue.color.float32[3]);
        }
        // Depth
        uint32_t hasD = (pInfo->pDepthAttachment && pInfo->pDepthAttachment->imageView) ? 1 : 0;
        g_icd.encoder.w_.writeU32(hasD);
        if (hasD) {
            g_icd.encoder.w_.writeU64((uint64_t)pInfo->pDepthAttachment->imageView);
            g_icd.encoder.w_.writeU32(pInfo->pDepthAttachment->loadOp);
            g_icd.encoder.w_.writeU32(pInfo->pDepthAttachment->storeOp);
            g_icd.encoder.w_.writeF32(pInfo->pDepthAttachment->clearValue.depthStencil.depth);
        }
        // Stencil
        uint32_t hasS = (pInfo->pStencilAttachment && pInfo->pStencilAttachment->imageView) ? 1 : 0;
        g_icd.encoder.w_.writeU32(hasS);
        if (hasS) {
            g_icd.encoder.w_.writeU64((uint64_t)pInfo->pStencilAttachment->imageView);
            g_icd.encoder.w_.writeU32(pInfo->pStencilAttachment->loadOp);
            g_icd.encoder.w_.writeU32(pInfo->pStencilAttachment->storeOp);
            g_icd.encoder.w_.writeU32(pInfo->pStencilAttachment->clearValue.depthStencil.stencil);
        }
        g_icd.encoder.w_.endCommand(off);
        return;
    }

    // Single color attachment — use existing encoder function (unchanged wire format)
    uint32_t loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    uint32_t storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    float cr = 0, cg = 0, cb_ = 0, ca = 1;
    if (pInfo->colorAttachmentCount > 0 && pInfo->pColorAttachments) {
        loadOp = pInfo->pColorAttachments[0].loadOp;
        storeOp = pInfo->pColorAttachments[0].storeOp;
        cr = pInfo->pColorAttachments[0].clearValue.color.float32[0];
        cg = pInfo->pColorAttachments[0].clearValue.color.float32[1];
        cb_ = pInfo->pColorAttachments[0].clearValue.color.float32[2];
        ca = pInfo->pColorAttachments[0].clearValue.color.float32[3];
    }
    uint64_t imageViewId = 0;
    if (pInfo->colorAttachmentCount > 0 && pInfo->pColorAttachments)
        imageViewId = resolveViewId((uint64_t)pInfo->pColorAttachments[0].imageView);

    uint32_t hasDepth = 0; uint64_t depthViewId = 0;
    uint32_t depthLoadOp = 0, depthStoreOp = 0; float clearDepth = 1.0f;
    if (pInfo->pDepthAttachment && pInfo->pDepthAttachment->imageView != VK_NULL_HANDLE) {
        hasDepth = 1; depthViewId = (uint64_t)pInfo->pDepthAttachment->imageView;
        depthLoadOp = pInfo->pDepthAttachment->loadOp; depthStoreOp = pInfo->pDepthAttachment->storeOp;
        clearDepth = pInfo->pDepthAttachment->clearValue.depthStencil.depth;
    }
    uint32_t hasStencil = 0; uint64_t stencilViewId = 0;
    uint32_t stencilLoadOp = 0, stencilStoreOp = 0; uint32_t clearStencil = 0;
    if (pInfo->pStencilAttachment && pInfo->pStencilAttachment->imageView != VK_NULL_HANDLE) {
        hasStencil = 1; stencilViewId = (uint64_t)pInfo->pStencilAttachment->imageView;
        stencilLoadOp = pInfo->pStencilAttachment->loadOp; stencilStoreOp = pInfo->pStencilAttachment->storeOp;
        clearStencil = pInfo->pStencilAttachment->clearValue.depthStencil.stencil;
    }
    g_icd.encoder.cmdBeginRendering(toId(cb),
        pInfo->renderArea.offset.x, pInfo->renderArea.offset.y,
        pInfo->renderArea.extent.width, pInfo->renderArea.extent.height,
        loadOp, storeOp, cr, cg, cb_, ca, imageViewId,
        hasDepth, depthViewId, depthLoadOp, depthStoreOp, clearDepth,
        hasStencil, stencilViewId, stencilLoadOp, stencilStoreOp, clearStencil);
}
static void VKAPI_CALL icd_vkCmdEndRendering(VkCommandBuffer cb) {
    g_icd.encoder.cmdEndRendering(toId(cb));
}
static void VKAPI_CALL icd_vkCmdSetCullMode(VkCommandBuffer cb, VkCullModeFlags mode) {
    g_icd.encoder.cmdSetCullMode(toId(cb), mode);
}
static void VKAPI_CALL icd_vkCmdSetFrontFace(VkCommandBuffer cb, VkFrontFace face) {
    g_icd.encoder.cmdSetFrontFace(toId(cb), face);
}
static void VKAPI_CALL icd_vkCmdSetPrimitiveTopology(VkCommandBuffer cb, VkPrimitiveTopology topology) {
    g_icd.encoder.cmdSetPrimitiveTopology(toId(cb), (uint32_t)topology);
}
static void VKAPI_CALL icd_vkCmdSetViewportWithCount(VkCommandBuffer cb, uint32_t count, const VkViewport* vps) {
    if (count > 1) {
        static int vpWarn = 0;
        if (vpWarn < 5) { vpWarn++; fprintf(stderr, "[ICD] WARNING: SetViewportWithCount count=%u (only first used)\n", count); }
    }
    if (count > 0 && vps) {
        g_icd.encoder.cmdSetViewport(toId(cb), vps[0].x, vps[0].y, vps[0].width, vps[0].height, vps[0].minDepth, vps[0].maxDepth);
    }
}
static void VKAPI_CALL icd_vkCmdSetScissorWithCount(VkCommandBuffer cb, uint32_t count, const VkRect2D* rects) {
    if (count > 0 && rects) {
        g_icd.encoder.cmdSetScissor(toId(cb), rects[0].offset.x, rects[0].offset.y, rects[0].extent.width, rects[0].extent.height);
    }
}
static void VKAPI_CALL icd_vkCmdSetDepthTestEnable(VkCommandBuffer cb, VkBool32 enable) {
    g_icd.encoder.cmdSetDepthTestEnable(toId(cb), enable);
}
static void VKAPI_CALL icd_vkCmdSetDepthWriteEnable(VkCommandBuffer cb, VkBool32 enable) {
    g_icd.encoder.cmdSetDepthWriteEnable(toId(cb), enable);
}
static void VKAPI_CALL icd_vkCmdSetDepthCompareOp(VkCommandBuffer cb, VkCompareOp op) {
    g_icd.encoder.cmdSetDepthCompareOp(toId(cb), (uint32_t)op);
}
static void VKAPI_CALL icd_vkCmdSetDepthBoundsTestEnable(VkCommandBuffer cb, VkBool32 enable) {
    g_icd.encoder.cmdSetDepthBoundsTestEnable(toId(cb), enable);
}
static void VKAPI_CALL icd_vkCmdSetStencilTestEnable(VkCommandBuffer cb, VkBool32 enable) {
    g_icd.encoder.cmdSetStencilTestEnable(toId(cb), enable);
}
static void VKAPI_CALL icd_vkCmdSetStencilOp(VkCommandBuffer cb, VkStencilFaceFlags faceMask,
    VkStencilOp failOp, VkStencilOp passOp, VkStencilOp depthFailOp, VkCompareOp compareOp) {
    g_icd.encoder.cmdSetStencilOp(toId(cb), (uint32_t)faceMask,
        (uint32_t)failOp, (uint32_t)passOp, (uint32_t)depthFailOp, (uint32_t)compareOp);
}
static void VKAPI_CALL icd_vkCmdSetRasterizerDiscardEnable(VkCommandBuffer cb, VkBool32 enable) {
    g_icd.encoder.cmdSetRasterizerDiscardEnable(toId(cb), enable);
}
static void VKAPI_CALL icd_vkCmdSetDepthBias(VkCommandBuffer cb, float constantFactor, float clamp, float slopeFactor) {
    g_icd.encoder.cmdSetDepthBias(toId(cb), constantFactor, clamp, slopeFactor);
}
static void VKAPI_CALL icd_vkCmdSetDepthBiasEnable(VkCommandBuffer cb, VkBool32 enable) {
    g_icd.encoder.cmdSetDepthBiasEnable(toId(cb), enable);
}
static void VKAPI_CALL icd_vkCmdSetPrimitiveRestartEnable(VkCommandBuffer cb, VkBool32 enable) {
    g_icd.encoder.cmdSetPrimitiveRestartEnable(toId(cb), enable);
}
static void VKAPI_CALL icd_vkCmdBindVertexBuffers2(VkCommandBuffer cb, uint32_t firstBinding, uint32_t bindingCount,
    const VkBuffer* pBuffers, const VkDeviceSize* pOffsets, const VkDeviceSize* pSizes, const VkDeviceSize* pStrides) {
    std::vector<uint64_t> ids(bindingCount), offs(bindingCount), szs(bindingCount), strs(bindingCount);
    for (uint32_t i = 0; i < bindingCount; i++) {
        ids[i] = (uint64_t)pBuffers[i];
        offs[i] = pOffsets[i];
        szs[i] = pSizes ? pSizes[i] : VK_WHOLE_SIZE;
        strs[i] = pStrides ? pStrides[i] : 0;
    }
    g_icd.encoder.cmdBindVertexBuffers(toId(cb), firstBinding, bindingCount,
        ids.data(), offs.data(), szs.data(), strs.data());
}
static void VKAPI_CALL icd_vkCmdSetDepthBounds(VkCommandBuffer, float, float) {}
static void VKAPI_CALL icd_vkCmdSetStencilCompareMask(VkCommandBuffer cb, VkStencilFaceFlags faceMask, uint32_t compareMask) {
    g_icd.encoder.cmdSetStencilCompareMask(toId(cb), (uint32_t)faceMask, compareMask);
}
static void VKAPI_CALL icd_vkCmdSetStencilWriteMask(VkCommandBuffer cb, VkStencilFaceFlags faceMask, uint32_t writeMask) {
    g_icd.encoder.cmdSetStencilWriteMask(toId(cb), (uint32_t)faceMask, writeMask);
}
static void VKAPI_CALL icd_vkCmdDrawIndirect(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride) {
    g_icd.encoder.cmdDrawIndirect(toId(cb), (uint64_t)buffer, offset, drawCount, stride);
}
static void VKAPI_CALL icd_vkCmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride) {
    g_icd.encoder.cmdDrawIndexedIndirect(toId(cb), (uint64_t)buffer, offset, drawCount, stride);
}

// Descriptor update template
static VkResult VKAPI_CALL icd_vkCreateDescriptorUpdateTemplate(VkDevice,
    const VkDescriptorUpdateTemplateCreateInfo* pInfo, const VkAllocationCallbacks*, VkDescriptorUpdateTemplate* p)
{
    ENC_LOCK;
    uint64_t id = g_icd.handles.alloc();
    *p = (VkDescriptorUpdateTemplate)id;
    // Save template entries so UpdateDescriptorSetWithTemplate can interpret pData
    IcdState::DescriptorTemplateInfo info;
    info.entries.assign(pInfo->pDescriptorUpdateEntries,
                        pInfo->pDescriptorUpdateEntries + pInfo->descriptorUpdateEntryCount);
    g_icd.descriptorTemplates[id] = std::move(info);
    fprintf(stderr, "[ICD] CreateDescriptorUpdateTemplate: id=%llu entries=%u\n",
            (unsigned long long)id, pInfo->descriptorUpdateEntryCount);
    return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkDestroyDescriptorUpdateTemplate(VkDevice, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks*) {
    ENC_LOCK;
    g_icd.descriptorTemplates.erase((uint64_t)t);
}
static void VKAPI_CALL icd_vkUpdateDescriptorSetWithTemplate(VkDevice,
    VkDescriptorSet dstSet, VkDescriptorUpdateTemplate tmpl, const void* pData)
{
    uint64_t tmplId = (uint64_t)tmpl;
    auto it = g_icd.descriptorTemplates.find(tmplId);
    if (it == g_icd.descriptorTemplates.end()) return;

    // Convert template update to regular VkWriteDescriptorSet array
    const auto& entries = it->second.entries;
    std::vector<VkWriteDescriptorSet> writes(entries.size());
    std::vector<std::vector<VkDescriptorImageInfo>> allImageInfos(entries.size());
    std::vector<std::vector<VkDescriptorBufferInfo>> allBufferInfos(entries.size());

    for (size_t i = 0; i < entries.size(); i++) {
        const auto& e = entries[i];
        writes[i] = {};
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = dstSet;
        writes[i].dstBinding = e.dstBinding;
        writes[i].dstArrayElement = e.dstArrayElement;
        writes[i].descriptorCount = e.descriptorCount;
        writes[i].descriptorType = e.descriptorType;

        bool isImage = (e.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
                        e.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                        e.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                        e.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                        e.descriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT);
        bool isBuffer = (e.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                         e.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                         e.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
                         e.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC);

        if (isImage) {
            allImageInfos[i].resize(e.descriptorCount);
            for (uint32_t j = 0; j < e.descriptorCount; j++) {
                const auto* src = reinterpret_cast<const VkDescriptorImageInfo*>(
                    static_cast<const char*>(pData) + e.offset + j * e.stride);
                allImageInfos[i][j] = *src;
            }
            writes[i].pImageInfo = allImageInfos[i].data();
        } else if (isBuffer) {
            allBufferInfos[i].resize(e.descriptorCount);
            for (uint32_t j = 0; j < e.descriptorCount; j++) {
                const auto* src = reinterpret_cast<const VkDescriptorBufferInfo*>(
                    static_cast<const char*>(pData) + e.offset + j * e.stride);
                allBufferInfos[i][j] = *src;
            }
            writes[i].pBufferInfo = allBufferInfos[i].data();
        }
    }

    // Encode as regular UpdateDescriptorSets
    g_icd.encoder.cmdUpdateDescriptorSets(1, (uint32_t)writes.size(), writes.data());
}

// vkCmdBindDescriptorSets2 (Vulkan 1.4 / VK_KHR_maintenance6)
// Wraps to the standard vkCmdBindDescriptorSets
static void VKAPI_CALL icd_vkCmdBindDescriptorSets2KHR(
    VkCommandBuffer cb, const void* pBindInfo /* VkBindDescriptorSetsInfoKHR* */)
{
    // VkBindDescriptorSetsInfoKHR layout:
    // sType, pNext, stageFlags, layout, firstSet, descriptorSetCount, pDescriptorSets,
    // dynamicOffsetCount, pDynamicOffsets
    struct BindInfo {
        VkStructureType sType;
        const void* pNext;
        VkShaderStageFlags stageFlags;
        VkPipelineLayout layout;
        uint32_t firstSet;
        uint32_t descriptorSetCount;
        const VkDescriptorSet* pDescriptorSets;
        uint32_t dynamicOffsetCount;
        const uint32_t* pDynamicOffsets;
    };
    const auto* info = static_cast<const BindInfo*>(pBindInfo);

    std::vector<uint64_t> setIds(info->descriptorSetCount);
    for (uint32_t i = 0; i < info->descriptorSetCount; i++)
        setIds[i] = (uint64_t)info->pDescriptorSets[i];

    g_icd.encoder.cmdBindDescriptorSets(toId(cb),
        VK_PIPELINE_BIND_POINT_GRAPHICS, (uint64_t)info->layout,
        info->firstSet, info->descriptorSetCount, setIds.data(),
        info->dynamicOffsetCount, info->pDynamicOffsets);
}

// Push descriptor set (VK_KHR_push_descriptor)
static void VKAPI_CALL icd_vkCmdPushDescriptorSetKHR(
    VkCommandBuffer cb, VkPipelineBindPoint bindPoint,
    VkPipelineLayout layout, uint32_t set,
    uint32_t writeCount, const VkWriteDescriptorSet* pWrites)
{
    // Flush buffer data for any buffer descriptors
    for (uint32_t i = 0; i < writeCount; i++) {
        if (pWrites[i].pBufferInfo) {
            for (uint32_t j = 0; j < pWrites[i].descriptorCount; j++) {
                auto& bi = pWrites[i].pBufferInfo[j];
                if (bi.buffer)
                    g_icd.flushBufferRange((uint64_t)bi.buffer, bi.offset, bi.range);
            }
        }
    }

    std::vector<uint64_t> dstBindings;
    std::vector<uint32_t> descCounts, descTypes;
    std::vector<uint64_t> samplerIds, imageViewIds;
    std::vector<uint32_t> imageLayouts;
    std::vector<uint64_t> bufferIds, bufferOffsets, bufferRanges;

    for (uint32_t i = 0; i < writeCount; i++) {
        dstBindings.push_back(pWrites[i].dstBinding);
        descCounts.push_back(pWrites[i].descriptorCount);
        descTypes.push_back(pWrites[i].descriptorType);
        for (uint32_t j = 0; j < pWrites[i].descriptorCount; j++) {
            if (pWrites[i].pImageInfo) {
                samplerIds.push_back((uint64_t)pWrites[i].pImageInfo[j].sampler);
                imageViewIds.push_back((uint64_t)pWrites[i].pImageInfo[j].imageView);
                imageLayouts.push_back(pWrites[i].pImageInfo[j].imageLayout);
            } else {
                samplerIds.push_back(0); imageViewIds.push_back(0); imageLayouts.push_back(0);
            }
            if (pWrites[i].pBufferInfo) {
                bufferIds.push_back((uint64_t)pWrites[i].pBufferInfo[j].buffer);
                bufferOffsets.push_back(pWrites[i].pBufferInfo[j].offset);
                bufferRanges.push_back(pWrites[i].pBufferInfo[j].range);
            } else {
                bufferIds.push_back(0); bufferOffsets.push_back(0); bufferRanges.push_back(0);
            }
        }
    }

    g_icd.encoder.cmdPushDescriptorSet(
        toId(cb), bindPoint, (uint64_t)layout, set,
        writeCount, dstBindings.data(), descCounts.data(), descTypes.data(),
        samplerIds.data(), imageViewIds.data(), imageLayouts.data(),
        bufferIds.data(), bufferOffsets.data(), bufferRanges.data(),
        (uint32_t)samplerIds.size());
}

// Push descriptor set with template (VK_KHR_push_descriptor + descriptor_update_template)
static void VKAPI_CALL icd_vkCmdPushDescriptorSetWithTemplateKHR(
    VkCommandBuffer cb, VkDescriptorUpdateTemplate tmpl,
    VkPipelineLayout layout, uint32_t set, const void* pData)
{
    uint64_t tmplId = (uint64_t)tmpl;
    auto it = g_icd.descriptorTemplates.find(tmplId);
    if (it == g_icd.descriptorTemplates.end()) return;

    const auto& entries = it->second.entries;
    std::vector<uint64_t> dstBindings;
    std::vector<uint32_t> descCounts, descTypes;
    std::vector<uint64_t> samplerIds, imageViewIds;
    std::vector<uint32_t> imageLayouts;
    std::vector<uint64_t> bufferIds, bufferOffsets, bufferRanges;

    for (const auto& e : entries) {
        dstBindings.push_back(e.dstBinding);
        descCounts.push_back(e.descriptorCount);
        descTypes.push_back(e.descriptorType);

        bool isImage = (e.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
                        e.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                        e.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                        e.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                        e.descriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT);

        for (uint32_t j = 0; j < e.descriptorCount; j++) {
            if (isImage) {
                const auto* info = reinterpret_cast<const VkDescriptorImageInfo*>(
                    static_cast<const char*>(pData) + e.offset + j * e.stride);
                samplerIds.push_back((uint64_t)info->sampler);
                imageViewIds.push_back((uint64_t)info->imageView);
                imageLayouts.push_back(info->imageLayout);
                bufferIds.push_back(0); bufferOffsets.push_back(0); bufferRanges.push_back(0);
            } else {
                samplerIds.push_back(0); imageViewIds.push_back(0); imageLayouts.push_back(0);
                const auto* info = reinterpret_cast<const VkDescriptorBufferInfo*>(
                    static_cast<const char*>(pData) + e.offset + j * e.stride);
                bufferIds.push_back((uint64_t)info->buffer);
                bufferOffsets.push_back(info->offset);
                bufferRanges.push_back(info->range);
            }
        }
    }

    g_icd.encoder.cmdPushDescriptorSet(
        toId(cb), VK_PIPELINE_BIND_POINT_GRAPHICS, (uint64_t)layout, set,
        (uint32_t)entries.size(), dstBindings.data(), descCounts.data(), descTypes.data(),
        samplerIds.data(), imageViewIds.data(), imageLayouts.data(),
        bufferIds.data(), bufferOffsets.data(), bufferRanges.data(),
        (uint32_t)samplerIds.size());
}

// Private data
static VkResult VKAPI_CALL icd_vkCreatePrivateDataSlot(VkDevice, const VkPrivateDataSlotCreateInfo*, const VkAllocationCallbacks*, VkPrivateDataSlot* p) {
    *p = (VkPrivateDataSlot)g_icd.handles.alloc(); return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkDestroyPrivateDataSlot(VkDevice, VkPrivateDataSlot, const VkAllocationCallbacks*) {}
static VkResult VKAPI_CALL icd_vkSetPrivateData(VkDevice, VkObjectType, uint64_t, VkPrivateDataSlot, uint64_t) { return VK_SUCCESS; }
static void VKAPI_CALL icd_vkGetPrivateData(VkDevice, VkObjectType, uint64_t, VkPrivateDataSlot, uint64_t* p) { *p = 0; }

static VkResult VKAPI_CALL icd_vkDeviceWaitIdle(VkDevice) {
    if (g_icd.deviceLost_.load(std::memory_order_acquire)) return VK_ERROR_DEVICE_LOST;
    return VK_SUCCESS;
}

// --- Swapchain ---
static VkResult VKAPI_CALL icd_vkCreateSwapchainKHR(
    VkDevice, const VkSwapchainCreateInfoKHR* pInfo, const VkAllocationCallbacks*, VkSwapchainKHR* p)
{
    ICD_TRACE("CreateSwap");
    uint64_t id = g_icd.handles.alloc();
    *p = (VkSwapchainKHR)id;

    {
        char buf[256];
        snprintf(buf, sizeof(buf),
            "[ICD] CreateSwapchain: scId=%llu extent=%ux%u fmt=%u imageCount=%u presentMode=%u oldSwapchain=%llu tid=%u",
            (unsigned long long)id,
            pInfo->imageExtent.width, pInfo->imageExtent.height,
            (unsigned)pInfo->imageFormat, pInfo->minImageCount,
            (unsigned)pInfo->presentMode,
            (unsigned long long)(uintptr_t)pInfo->oldSwapchain,
            GetCurrentThreadId());
        icdDbg(buf);
    }

    if (g_icd.videoWindowsEnabled) {
        auto window = surfaceWindow(pInfo->surface);
        std::lock_guard<std::mutex> lock(g_icd.windowMutex);
        g_icd.videoWindows[*p] = {window, pInfo->imageExtent};
    } else {
        g_icd.swapchainExtent = pInfo->imageExtent;
        g_icd.swapchainFormat = pInfo->imageFormat;
    }

    // Keep in-flight replies in wire order, including allocation results.
    // Clearing the FIFO on resize associates old replies with new requests.
    {
        std::lock_guard<std::mutex> al(g_icd.acquireMutex_);
        g_icd.imageIndexReady_ = false;
    }
    g_icd.firstPresented_ = false;
    if (!g_icd.videoWindowsEnabled) g_icd.acquireNextIdx_ = 0;

    // Tell host to create swapchain
    {
        ENC_LOCK;
        g_icd.encoder.cmdBridgeCreateSwapchain(1, id,
            pInfo->imageExtent.width, pInfo->imageExtent.height,
            g_icd.swapchainImageCount);
        // (Batch-split) Send immediately — see icd_vkDestroySwapchainKHR comment.
        // Pairs the Create with its own response window so the host can finish
        // image+memory allocation before the next batch of frame commands lands.
        g_icd.sendBatchLocked(false);
    }

    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroySwapchainKHR(VkDevice, VkSwapchainKHR sc, const VkAllocationCallbacks*) {
    if (!sc) return;
    if (g_icd.videoWindowsEnabled) {
        std::lock_guard<std::mutex> lock(g_icd.windowMutex);
        g_icd.videoWindows.erase(sc);
        if (g_icd.outputChain == (uint64_t)sc) {
            g_icd.outputChain = 0;
            g_icd.presentHwnd = nullptr;
        }
    }
    // A1.5a: forward destroy to host so it can release VkSwapchainKHR + sentinel
    // images + image views. Without this, every guest-side resolution change
    // leaks one swapchain on host (driver still references), and reverse swap-
    // chain images (0xFFF00000+i) get clobbered in images_ map but the old
    // VkImage handles stay live — driver internal resource pressure grows.
    {
        char buf[128];
        snprintf(buf, sizeof(buf),
            "[ICD] DestroySwapchain: scId=%llu tid=%u (batch-split)",
            (unsigned long long)(uintptr_t)sc, GetCurrentThreadId());
        icdDbg(buf);
    }
    ENC_LOCK;
    g_icd.encoder.cmdBridgeDestroySwapchain((uint64_t)sc);
    // (Batch-split) Send immediately so host processes the destroy in its own
    // batch — separates swapchain lifecycle from frame commands. Reduces host
    // worker single-batch complexity during resize burst (previously 1 batch
    // contained: Destroy + Create + ~17 new images + ImageViews + new CBs all
    // mixed with frame draws). NVIDIA driver is less stressed under this
    // model, observed under 16:9→4:3 switches that trigger frequent device
    // reset cycles.
    g_icd.sendBatchLocked(false);
}

static VkResult VKAPI_CALL icd_vkGetSwapchainImagesKHR(
    VkDevice, VkSwapchainKHR sc, uint32_t* pCount, VkImage* pImages)
{
    if (!pImages) { *pCount = g_icd.swapchainImageCount; return VK_SUCCESS; }
    uint32_t n = g_icd.swapchainImageCount;
    if (*pCount < n) n = *pCount;
    for (uint32_t i = 0; i < n; i++)
        pImages[i] = (VkImage)vdv::swapImage(g_icd.videoEnabled ? uint64_t(sc) : 0, i);
    *pCount = n;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkAcquireNextImageKHR(
    VkDevice, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore, VkFence, uint32_t* pIndex)
{
    ICD_TRACE("AcqNextImg");
    g_icd.wdCounters_[IcdState::WD_ACQUIRE_NEXT_IMG].fetch_add(1, std::memory_order_relaxed);
    if (g_icd.deviceLost_.load(std::memory_order_acquire)) return VK_ERROR_DEVICE_LOST;
    // A window resize invalidates the old Win32 extent. DXVK may otherwise
    // keep the previous surface and silently rescale the new back buffer.
    RECT rc{};
    HWND window = g_icd.presentHwnd.load();
    auto extent = g_icd.swapchainExtent;
    if (g_icd.videoWindowsEnabled) {
        std::lock_guard<std::mutex> lock(g_icd.windowMutex);
        auto it = g_icd.videoWindows.find(sc);
        if (it == g_icd.videoWindows.end()) return VK_ERROR_OUT_OF_DATE_KHR;
        window = it->second.hwnd;
        extent = it->second.extent;
    }
    if (window && !IsIconic(window) &&
        GetClientRect(window, &rc) && rc.right > 0 && rc.bottom > 0 &&
        (uint32_t(rc.right) != extent.width ||
         uint32_t(rc.bottom) != extent.height))
        return VK_ERROR_OUT_OF_DATE_KHR;
    // Async protocol with bounded in-flight: allow up to MAX_IN_FLIGHT present
    // batches before blocking. Guest rotates imageIndex locally; host uses its
    // own currentImageIndex for rendering. Old frames are naturally skipped.
    constexpr size_t MAX_IN_FLIGHT = 2;
    if (g_icd.firstPresented_) {
        std::unique_lock<std::mutex> lock(g_icd.acquireMutex_);
        g_icd.acquireCV_.wait_for(lock, std::chrono::milliseconds(100), [&] {
            if (!g_icd.recvRunning_ || g_icd.deviceLost_.load()) return true;
            std::lock_guard<std::mutex> ql(g_icd.pendingQueueMutex_);
            return g_icd.pendingResponseQueue_.size() < MAX_IN_FLIGHT;
        });
        if (g_icd.deviceLost_.load(std::memory_order_acquire)) return VK_ERROR_DEVICE_LOST;
    }
    // Rotating local index — not tied to host's currentImageIndex.
    // Stored on IcdState (not function-local static) so multi-swapchain
    // rebinds restart from 0 with the swapchain.
    if (g_icd.videoWindowsEnabled) {
        std::lock_guard<std::mutex> lock(g_icd.windowMutex);
        auto& next = g_icd.videoWindows.at(sc).next;
        *pIndex = next;
        next = (next + 1) % g_icd.swapchainImageCount;
    } else {
        *pIndex = g_icd.acquireNextIdx_;
        g_icd.acquireNextIdx_ = (g_icd.acquireNextIdx_ + 1) % g_icd.swapchainImageCount;
    }
    // Clear per-frame buffer flush dedup set
    {
        std::lock_guard<std::mutex> lk(g_icd.flushedBuffersMutex_);
        g_icd.flushedBuffersThisFrame_.clear();
    }
    return VK_SUCCESS;
}

// Only direct-present a fully visible foreground client. Never paint over
// another guest window, an open menu, or the non-client frame.
static bridge::OverlayFrame guestOverlayFrame(HWND client) {
    if (!client || GetSystemMetrics(SM_CMONITORS) != 1) return {};
    HWND root = GetAncestor(client, GA_ROOT);
    if (!root || GetForegroundWindow() != root || !IsWindowVisible(client) || IsIconic(root))
        return {};
    GUITHREADINFO gui{sizeof(gui)};
    if (!GetGUIThreadInfo(0, &gui) ||
        (gui.flags & (GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE)))
        return {};
    RECT r{};
    POINT p{};
    if (!GetClientRect(client, &r) || !ClientToScreen(client, &p)) return {};
    OffsetRect(&r, p.x, p.y);
    const int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    if (r.left < 0 || r.top < 0 || r.right > w || r.bottom > h || IsRectEmpty(&r))
        return {};
    HWND above = GetTopWindow(nullptr);
    for (int i = 0; above && above != root && i < 256; ++i) {
        RECT box{}, overlap{};
        if (IsWindowVisible(above) && !IsIconic(above) &&
            (!GetWindowRect(above, &box) || IntersectRect(&overlap, &r, &box)))
            return {};
        above = GetWindow(above, GW_HWNDNEXT);
    }
    if (above != root) return {};
    bridge::OverlayFrame frame{{r.left, r.top, uint32_t(r.right-r.left),
                                uint32_t(r.bottom-r.top), uint32_t(w), uint32_t(h)}};
    // The OS cursor lives above the guest framebuffer, outside the Vulkan image.
    // Preserve custom pointers via the normal guest display. Never send handles.
    CURSORINFO ci{sizeof(ci)};
    if (!GetCursorInfo(&ci)) return {};
    if ((ci.flags & CURSOR_SHOWING) && PtInRect(&r, ci.ptScreenPos)) {
        static HCURSOR arrow = LoadCursor(nullptr, IDC_ARROW);
        if (!arrow || ci.hCursor != arrow) return {};
        frame.arrowX = ci.ptScreenPos.x - r.left;
        frame.arrowY = ci.ptScreenPos.y - r.top;
    }
    return frame;
}

static VkResult VKAPI_CALL icd_vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR* pInfo)
{
    ICD_TRACE("Present");
    g_icd.wdCounters_[IcdState::WD_QUEUE_PRESENT].fetch_add(1, std::memory_order_relaxed);
    if (g_icd.deviceLost_.load(std::memory_order_acquire)) return VK_ERROR_DEVICE_LOST;
    static const bool overlay = [] {
        const char* mode = getenv("VBOXGPU_OVERLAY");
        auto dir=getenv("VBOXGPU_BULK_DIR");
        if(g_icd.videoWindowsEnabled && dir)
            return GetFileAttributesA((std::string(dir)+"\\video-overlay-v1.txt").c_str())!=INVALID_FILE_ATTRIBUTES;
        return mode && !strcmp(mode, "1");
    }();
    auto sc = pInfo->pSwapchains[0];
    HWND window = g_icd.presentHwnd.load();
    bool publish = true;
    if (g_icd.videoWindowsEnabled) {
        std::lock_guard<std::mutex> lock(g_icd.windowMutex);
        auto it = g_icd.videoWindows.find(sc);
        if (it == g_icd.videoWindows.end()) return VK_ERROR_OUT_OF_DATE_KHR;
        auto& state = it->second;
        window = state.hwnd;
        auto root = GetAncestor(window, GA_ROOT);
        HWND active = g_icd.presentHwnd.load();
        bool visible = window && IsWindowVisible(window) && root && !IsIconic(root);
        // A single display lane cannot interleave two Flutter windows.
        // Prefer the active player, retaining it while menus have focus.
        publish = visible && (active == window || !active || !IsWindowVisible(active) ||
            IsIconic(GetAncestor(active, GA_ROOT)) || GetForegroundWindow() == root);
        if (publish) {
            g_icd.outputChain = (uint64_t)sc;
            g_icd.presentHwnd = window;
        }
        if (state.output != int(publish)) {
            char msg[192], cls[60]{};
            GetClassNameA(window,cls,sizeof(cls));
            snprintf(msg,sizeof(msg),"[VideoWindow] sc=%llu hwnd=%p class=%s visible=%d output=%d live=%zu",
                (uint64_t)sc,window,cls,int(visible),int(publish),g_icd.videoWindows.size());
            icdDbg(msg);
            state.output = int(publish);
        }
    }
    // Keep each window's signal, present and batch boundary together.
    std::unique_lock<std::recursive_mutex> presentLock(g_icd.encoder.mutex_, std::defer_lock);
    if (g_icd.videoWindowsEnabled) presentLock.lock();
    if (publish) {
        bridge::OverlayFrame frame{};
        if (overlay) frame = guestOverlayFrame(window);
        g_icd.encoder.cmdBridgeQueuePresent(2, (uint64_t)sc,
            pInfo->waitSemaphoreCount ? (uint64_t)pInfo->pWaitSemaphores[0] : 0, overlay ? &frame : nullptr);
    } else {
        // Consume the binary signal and rotate this offscreen ring without
        // reading back a hidden window or changing the active overlay.
        for (uint32_t i = 0; i < pInfo->waitSemaphoreCount; ++i)
            g_icd.encoder.cmdQueueSubmit(toId(q), 0, (uint64_t)pInfo->pWaitSemaphores[i], 0, 0);
        g_icd.encoder.cmdBridgeAcquireNextImage((uint64_t)sc, 0);
    }

    // Walk pNext for VkSwapchainPresentFenceInfoEXT (sType=1000275001) —
    // DXVK presenter attaches fences that must be signaled after present completes.
    // Forward them as empty QueueSubmit so the host signals them after present.
    {
        struct PresentFenceInfo { VkStructureType sType; const void* pNext; uint32_t swapchainCount; const VkFence* pFences; };
        const VkBaseInStructure* pNext = reinterpret_cast<const VkBaseInStructure*>(pInfo->pNext);
        while (pNext) {
            if (pNext->sType == (VkStructureType)1000275001) { // VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT
                auto* fi = reinterpret_cast<const PresentFenceInfo*>(pNext);
                for (uint32_t i = 0; i < pInfo->swapchainCount; i++) {
                    if (fi->pFences[i])
                        g_icd.encoder.cmdQueueSubmit(toId(q), 0, 0, 0, (uint64_t)fi->pFences[i]);
                }
                break;
            }
            pNext = pNext->pNext;
        }
    }

    // Fire-and-forget: send batch to host. Recv thread will receive the response,
    // update currentImageIndex, blit the frame, and signal acquireCV_.
    if (!g_icd.sendBatch(publish)) {
        icdDbg("[ICD] QueuePresent: sendBatch FAILED — host disconnected?");
        return VK_ERROR_DEVICE_LOST;
    }
    if (presentLock.owns_lock()) presentLock.unlock();
    g_icd.firstPresented_ = true;

    // Flutter retains a hidden swapchain for reuse after the player closes.
    // Avoid sending the same hidden window at full speed indefinitely. Allow
    // startup and transitions, and never delay a merely obscured window.
    if (g_icd.videoWindowsEnabled) {
        static thread_local ULONGLONG hiddenSince = 0;
        if (!publish) {
            const auto now = GetTickCount64();
            if (!hiddenSince) hiddenSince = now;
            if (now - hiddenSince > 1000)
                std::this_thread::sleep_for(std::chrono::milliseconds(125));
        } else {
            hiddenSince = 0;
        }
    }

#ifdef VBOXGPU_DEBUG_SCREENSHOTS
    // Debug: save first few returned frames to BMP for verification
    std::lock_guard<std::mutex> lockPixels(screenshotMutex);
    static int dbgFrameCount = 0;
    dbgFrameCount++;
    if (g_icd.frameValid && (dbgFrameCount == 5 || dbgFrameCount == 30)) {
        char path[256];
        snprintf(path, sizeof(path), "S:\\bld\\vboxgpu\\guest_frame%d.bmp", dbgFrameCount);
        FILE* f = fopen(path, "wb");
        if (f) {
            uint32_t w = g_icd.frameWidth, h = g_icd.frameHeight;
            uint32_t rowStride = (w * 4 + 3u) & ~3u;
            uint32_t pixelDataSize = rowStride * h;
            uint32_t fileSize = 14 + 40 + pixelDataSize;
            uint8_t fh[14] = {}; fh[0]='B'; fh[1]='M';
            *(uint32_t*)(fh+2) = fileSize; *(uint32_t*)(fh+10) = 54;
            fwrite(fh, 1, 14, f);
            uint8_t dh[40] = {};
            *(uint32_t*)(dh+0) = 40;
            *(int32_t*)(dh+4) = w;
            *(int32_t*)(dh+8) = -(int32_t)h;
            *(uint16_t*)(dh+12) = 1; *(uint16_t*)(dh+14) = 32;
            *(uint32_t*)(dh+20) = pixelDataSize;
            fwrite(dh, 1, 40, f);
            fwrite(g_icd.framePixels.data(), 1, w * h * 4, f);
            fclose(f);
        }
    }
#endif

    return VK_SUCCESS;
}

// --- Functions DXVK needs during init ---

static VkResult VKAPI_CALL icd_vkEnumerateInstanceLayerProperties(uint32_t* pCount, VkLayerProperties*) {
    *pCount = 0;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkEnumerateInstanceVersion(uint32_t* pVersion) {
    *pVersion = VK_API_VERSION_1_3;
    return VK_SUCCESS;
}

static PFN_vkVoidFunction VKAPI_CALL icd_vkGetDeviceProcAddr(VkDevice device, const char* pName);

// --- Resource creation stubs (forward to encoder) ---

static VkResult VKAPI_CALL icd_vkCreateImageView(
    VkDevice, const VkImageViewCreateInfo* pInfo, const VkAllocationCallbacks*, VkImageView* p)
{
    ICD_TRACE("CreateImgView");
    ENC_LOCK;
    uint64_t id = g_icd.handles.alloc();
    *p = (VkImageView)id;
    g_icd.imageViewToImage[id] = (uint64_t)pInfo->image;
    g_icd.encoder.cmdCreateImageView(1, id, pInfo->flags, (uint64_t)pInfo->image,
        pInfo->viewType, pInfo->format,
        pInfo->components.r, pInfo->components.g, pInfo->components.b, pInfo->components.a,
        pInfo->subresourceRange.aspectMask, pInfo->subresourceRange.baseMipLevel,
        pInfo->subresourceRange.levelCount, pInfo->subresourceRange.baseArrayLayer,
        pInfo->subresourceRange.layerCount);
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroyImageView(VkDevice, VkImageView v, const VkAllocationCallbacks*) {
    ENC_LOCK;
    g_icd.imageViewToImage.erase((uint64_t)v);
    g_icd.encoder.cmdDestroyImageView(1, (uint64_t)v);
}

static VkResult VKAPI_CALL icd_vkCreateRenderPass(
    VkDevice, const VkRenderPassCreateInfo* pInfo, const VkAllocationCallbacks*, VkRenderPass* p)
{
    uint64_t id = g_icd.handles.alloc();
    *p = (VkRenderPass)id;

    std::vector<uint32_t> fmts, loads, stores, initLayouts, finalLayouts;
    for (uint32_t i = 0; i < pInfo->attachmentCount; i++) {
        fmts.push_back(pInfo->pAttachments[i].format);
        loads.push_back(pInfo->pAttachments[i].loadOp);
        stores.push_back(pInfo->pAttachments[i].storeOp);
        initLayouts.push_back(pInfo->pAttachments[i].initialLayout);
        finalLayouts.push_back(pInfo->pAttachments[i].finalLayout);
    }
    g_icd.encoder.cmdCreateRenderPass(1, id, pInfo->attachmentCount,
        fmts.data(), loads.data(), stores.data(), initLayouts.data(), finalLayouts.data());
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkCreateRenderPass2(VkDevice d, const VkRenderPassCreateInfo2* pInfo,
    const VkAllocationCallbacks* a, VkRenderPass* p)
{
    // Simplified: treat like CreateRenderPass
    uint64_t id = g_icd.handles.alloc();
    *p = (VkRenderPass)id;

    std::vector<uint32_t> fmts, loads, stores, initLayouts, finalLayouts;
    for (uint32_t i = 0; i < pInfo->attachmentCount; i++) {
        fmts.push_back(pInfo->pAttachments[i].format);
        loads.push_back(pInfo->pAttachments[i].loadOp);
        stores.push_back(pInfo->pAttachments[i].storeOp);
        initLayouts.push_back(pInfo->pAttachments[i].initialLayout);
        finalLayouts.push_back(pInfo->pAttachments[i].finalLayout);
    }
    g_icd.encoder.cmdCreateRenderPass(1, id, pInfo->attachmentCount,
        fmts.data(), loads.data(), stores.data(), initLayouts.data(), finalLayouts.data());
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroyRenderPass(VkDevice, VkRenderPass v, const VkAllocationCallbacks*) {
    g_icd.encoder.cmdDestroyRenderPass(1, (uint64_t)v);
}

static VkResult VKAPI_CALL icd_vkCreateShaderModule(
    VkDevice, const VkShaderModuleCreateInfo* pInfo, const VkAllocationCallbacks*, VkShaderModule* p)
{
    ICD_TRACE("CreateShader");
    uint64_t id = g_icd.handles.alloc();
    *p = (VkShaderModule)id;
    g_icd.encoder.cmdCreateShaderModule(1, id,
        pInfo->pCode, pInfo->codeSize);

    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroyShaderModule(VkDevice, VkShaderModule v, const VkAllocationCallbacks*) {
    g_icd.encoder.cmdDestroyShaderModule(1, (uint64_t)v);
}

static VkResult VKAPI_CALL icd_vkCreatePipelineLayout(
    VkDevice, const VkPipelineLayoutCreateInfo* pInfo, const VkAllocationCallbacks*, VkPipelineLayout* p)
{
    uint64_t id = g_icd.handles.alloc();
    *p = (VkPipelineLayout)id;

    std::vector<uint64_t> setLayoutIds(pInfo->setLayoutCount);
    for (uint32_t i = 0; i < pInfo->setLayoutCount; i++)
        setLayoutIds[i] = (uint64_t)pInfo->pSetLayouts[i];

    // Pack push constant ranges as flat u32 array (stageFlags, offset, size per range)
    std::vector<uint32_t> pushData(pInfo->pushConstantRangeCount * 3);
    for (uint32_t i = 0; i < pInfo->pushConstantRangeCount; i++) {
        pushData[i*3+0] = pInfo->pPushConstantRanges[i].stageFlags;
        pushData[i*3+1] = pInfo->pPushConstantRanges[i].offset;
        pushData[i*3+2] = pInfo->pPushConstantRanges[i].size;
    }
    g_icd.encoder.cmdCreatePipelineLayout(1, id,
        pInfo->setLayoutCount, setLayoutIds.data(),
        pInfo->pushConstantRangeCount, pushData.data());
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroyPipelineLayout(VkDevice, VkPipelineLayout v, const VkAllocationCallbacks*) {
    g_icd.encoder.cmdDestroyPipelineLayout(1, (uint64_t)v);
}

// Helper: find VkShaderModuleCreateInfo in pNext chain (used when shader_module_identifier is active)
static const VkShaderModuleCreateInfo* findShaderModuleCreateInfo(const void* pNext) {
    auto* base = reinterpret_cast<const VkBaseInStructure*>(pNext);
    while (base) {
        if (base->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO)
            return reinterpret_cast<const VkShaderModuleCreateInfo*>(base);
        base = base->pNext;
    }
    return nullptr;
}

static VkResult VKAPI_CALL icd_vkCreateGraphicsPipelines(
    VkDevice, VkPipelineCache, uint32_t count, const VkGraphicsPipelineCreateInfo* pInfos,
    const VkAllocationCallbacks*, VkPipeline* pPipelines)
{
    ICD_TRACE("CreateGfxPipe");
    for (uint32_t i = 0; i < count; i++) {
        uint64_t id = g_icd.handles.alloc();
        pPipelines[i] = (VkPipeline)id;

        fprintf(stderr, "[ICD] CreatePipeline: id=%llu flags=0x%x stages=%u rp=%llu pVIS=%p pRast=%p pBlend=%p\n",
                (unsigned long long)id, pInfos[i].flags, pInfos[i].stageCount,
                (unsigned long long)(uint64_t)pInfos[i].renderPass,
                (void*)pInfos[i].pVertexInputState, (void*)pInfos[i].pRasterizationState,
                (void*)pInfos[i].pColorBlendState);

        uint64_t vertMod = 0, fragMod = 0;
        uint64_t tcsMod = 0, tesMod = 0, gsMod = 0;
        if (pInfos[i].pStages) {
            for (uint32_t s = 0; s < pInfos[i].stageCount; s++) {
                uint64_t mod = (uint64_t)pInfos[i].pStages[s].module;

                // DXVK with graphics_pipeline_library may pass SPIR-V via pNext
                // even when module is non-null (the module may be an empty placeholder).
                // Always check pNext for real SPIR-V code.
                auto* smci = findShaderModuleCreateInfo(pInfos[i].pStages[s].pNext);
                fprintf(stderr, "[ICD] Pipeline stage %u: mod=%llu stage=0x%x pNext=%p smci=%p codeSize=%zu\n",
                        s, (unsigned long long)mod, pInfos[i].pStages[s].stage,
                        pInfos[i].pStages[s].pNext,
                        (void*)smci, smci ? smci->codeSize : 0);
                if (smci && smci->codeSize > 4) {
                    // pNext has real SPIR-V — create a proper shader module
                    mod = g_icd.handles.alloc();
                    g_icd.encoder.cmdCreateShaderModule(1, mod, smci->pCode, smci->codeSize);
                } else if (!mod) {
                    // No module and no pNext SPIR-V — nothing we can do
                }

                if (pInfos[i].pStages[s].stage == VK_SHADER_STAGE_VERTEX_BIT)
                    vertMod = mod;
                if (pInfos[i].pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
                    fragMod = mod;
                if (pInfos[i].pStages[s].stage == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT)
                    tcsMod = mod;
                if (pInfos[i].pStages[s].stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)
                    tesMod = mod;
                if (pInfos[i].pStages[s].stage == VK_SHADER_STAGE_GEOMETRY_BIT)
                    gsMod = mod;
            }
        }

        uint32_t w = 800, h = 600;
        if (pInfos[i].pViewportState && pInfos[i].pViewportState->pViewports) {
            w = (uint32_t)pInfos[i].pViewportState->pViewports[0].width;
            h = (uint32_t)pInfos[i].pViewportState->pViewports[0].height;
        }

        // Extract color/depth attachment format for dynamic rendering (renderPass == null)
        std::vector<VnEncoder::ColorTarget> targets;
        uint32_t count = UINT32_MAX, stencilFmt = 0;
        uint32_t colorFmt = 0;
        uint32_t depthFmt = 0;
        if (!pInfos[i].renderPass) {
            // Walk pNext for VkPipelineRenderingCreateInfo
            auto* base = reinterpret_cast<const VkBaseInStructure*>(pInfos[i].pNext);
            while (base) {
                if (base->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
                    auto* pri = reinterpret_cast<const VkPipelineRenderingCreateInfo*>(base);
                    if (pri->colorAttachmentCount > 0)
                        colorFmt = pri->pColorAttachmentFormats[0];
                    depthFmt = pri->depthAttachmentFormat;
                    stencilFmt = pri->stencilAttachmentFormat;
                    count = pri->colorAttachmentCount;
                    targets.resize(count);
                    const auto* blend = pInfos[i].pColorBlendState;
                    for (uint32_t j = 0; j < count; ++j) {
                        targets[j].format = pri->pColorAttachmentFormats[j];
                        if (blend && blend->pAttachments && j < blend->attachmentCount) {
                            const auto& a = blend->pAttachments[j];
                            targets[j].blend = {a.blendEnable, uint32_t(a.srcColorBlendFactor),
                                uint32_t(a.dstColorBlendFactor), uint32_t(a.colorBlendOp),
                                uint32_t(a.srcAlphaBlendFactor), uint32_t(a.dstAlphaBlendFactor),
                                uint32_t(a.alphaBlendOp), a.colorWriteMask};
                        }
                    }
                    break;
                }
                base = base->pNext;
            }
            if (!colorFmt) colorFmt = VK_FORMAT_B8G8R8A8_SRGB; // fallback
        }

        // Extract vertex input state
        std::vector<VnEncoder::VertexBinding> vtxBindings;
        std::vector<VnEncoder::VertexAttribute> vtxAttrs;
        if (pInfos[i].pVertexInputState) {
            auto* vis = pInfos[i].pVertexInputState;
            for (uint32_t b = 0; b < vis->vertexBindingDescriptionCount; b++) {
                auto& vb = vis->pVertexBindingDescriptions[b];
                vtxBindings.push_back({vb.binding, vb.stride, (uint32_t)vb.inputRate});
            }
            for (uint32_t a = 0; a < vis->vertexAttributeDescriptionCount; a++) {
                auto& va = vis->pVertexAttributeDescriptions[a];
                vtxAttrs.push_back({va.location, va.binding, (uint32_t)va.format, va.offset});
            }
        }

        // Extract blend state from first color attachment
        VnEncoder::BlendAttachment blendAtt{};
        const VnEncoder::BlendAttachment* pBlend = nullptr;
        if (pInfos[i].pColorBlendState && pInfos[i].pColorBlendState->attachmentCount > 0) {
            auto& att = pInfos[i].pColorBlendState->pAttachments[0];
            blendAtt.blendEnable = att.blendEnable;
            blendAtt.srcColorBlendFactor = att.srcColorBlendFactor;
            blendAtt.dstColorBlendFactor = att.dstColorBlendFactor;
            blendAtt.colorBlendOp = att.colorBlendOp;
            blendAtt.srcAlphaBlendFactor = att.srcAlphaBlendFactor;
            blendAtt.dstAlphaBlendFactor = att.dstAlphaBlendFactor;
            blendAtt.alphaBlendOp = att.alphaBlendOp;
            blendAtt.colorWriteMask = att.colorWriteMask;
            pBlend = &blendAtt;
        }

        std::vector<uint32_t> dynamicStates;
        if (pInfos[i].pDynamicState) {
            auto* dyn = pInfos[i].pDynamicState;
            for (uint32_t d = 0; d < dyn->dynamicStateCount; d++)
                dynamicStates.push_back((uint32_t)dyn->pDynamicStates[d]);
        }

        VnEncoder::PipelineState pipelineState{};
        pipelineState.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        pipelineState.polygonMode = VK_POLYGON_MODE_FILL;
        pipelineState.cullMode = VK_CULL_MODE_NONE;
        pipelineState.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        pipelineState.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        if (pInfos[i].pInputAssemblyState) {
            auto* ia = pInfos[i].pInputAssemblyState;
            pipelineState.topology = (uint32_t)ia->topology;
            pipelineState.primitiveRestartEnable = ia->primitiveRestartEnable;
        }
        if (pInfos[i].pRasterizationState) {
            auto* rs = pInfos[i].pRasterizationState;
            pipelineState.depthClampEnable = rs->depthClampEnable;
            pipelineState.rasterizerDiscardEnable = rs->rasterizerDiscardEnable;
            pipelineState.polygonMode = (uint32_t)rs->polygonMode;
            pipelineState.cullMode = (uint32_t)rs->cullMode;
            pipelineState.frontFace = (uint32_t)rs->frontFace;
            pipelineState.depthBiasEnable = rs->depthBiasEnable;
        }
        if (pInfos[i].pDepthStencilState) {
            auto* ds = pInfos[i].pDepthStencilState;
            pipelineState.depthTestEnable = ds->depthTestEnable;
            pipelineState.depthWriteEnable = ds->depthWriteEnable;
            pipelineState.depthCompareOp = (uint32_t)ds->depthCompareOp;
            pipelineState.depthBoundsTestEnable = ds->depthBoundsTestEnable;
            pipelineState.stencilTestEnable = ds->stencilTestEnable;
            pipelineState.stencilFront = {
                (uint32_t)ds->front.failOp, (uint32_t)ds->front.passOp,
                (uint32_t)ds->front.depthFailOp, (uint32_t)ds->front.compareOp,
                ds->front.compareMask, ds->front.writeMask, ds->front.reference
            };
            pipelineState.stencilBack = {
                (uint32_t)ds->back.failOp, (uint32_t)ds->back.passOp,
                (uint32_t)ds->back.depthFailOp, (uint32_t)ds->back.compareOp,
                ds->back.compareMask, ds->back.writeMask, ds->back.reference
            };
        }
        pipelineState.dynamicStateCount = (uint32_t)dynamicStates.size();
        pipelineState.dynamicStates = dynamicStates.data();

        // Extract tessellation / geometry extra stages
        VnEncoder::ExtraStages extraStages{};
        extraStages.tcsModuleId = tcsMod;
        extraStages.tesModuleId = tesMod;
        extraStages.gsModuleId = gsMod;
        if (pInfos[i].pTessellationState && tcsMod && tesMod) {
            extraStages.patchControlPoints = pInfos[i].pTessellationState->patchControlPoints;
        }
        const VnEncoder::ExtraStages* pExtra = (tcsMod || tesMod || gsMod) ? &extraStages : nullptr;

        if (tcsMod || tesMod || gsMod) {
            fprintf(stderr, "[ICD] Pipeline extra stages: tcs=%llu tes=%llu gs=%llu patchCP=%u\n",
                    (unsigned long long)tcsMod, (unsigned long long)tesMod,
                    (unsigned long long)gsMod, extraStages.patchControlPoints);
        }

        // Specialization map entries contain native size_t. Serialize only the
        // associated bytes, never the pointer or the ABI-dependent structure.
        VnStreamWriter constants;
        for (uint32_t j = 0; j < pInfos[i].stageCount; ++j) {
            const auto& stage = pInfos[i].pStages[j];
            auto* spec = stage.pSpecializationInfo;
            if (!spec || !spec->mapEntryCount) continue;
            constants.writeU32(stage.stage);
            constants.writeU32(spec->mapEntryCount);
            for (uint32_t k = 0; k < spec->mapEntryCount; ++k) {
                const auto& entry = spec->pMapEntries[k];
                if (entry.offset > spec->dataSize || entry.size > spec->dataSize - entry.offset ||
                    entry.size > UINT32_MAX) return VK_ERROR_INITIALIZATION_FAILED;
                constants.writeU32(entry.constantID);
                constants.writeU32(uint32_t(entry.size));
                constants.writeBytes(static_cast<const uint8_t*>(spec->pData) + entry.offset, entry.size);
            }
        }
        g_icd.encoder.cmdCreateGraphicsPipeline(1, id,
            (uint64_t)pInfos[i].renderPass, (uint64_t)pInfos[i].layout,
            vertMod, fragMod, w, h, colorFmt,
            (uint32_t)vtxBindings.size(), vtxBindings.data(),
            (uint32_t)vtxAttrs.size(), vtxAttrs.data(), depthFmt, pBlend,
            &pipelineState, pExtra, count, targets.data(), stencilFmt, &constants);

    }
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroyPipeline(VkDevice, VkPipeline v, const VkAllocationCallbacks*) {
    g_icd.encoder.cmdDestroyPipeline(1, (uint64_t)v);
}

static VkResult VKAPI_CALL icd_vkCreateFramebuffer(
    VkDevice, const VkFramebufferCreateInfo* pInfo, const VkAllocationCallbacks*, VkFramebuffer* p)
{
    uint64_t id = g_icd.handles.alloc();
    *p = (VkFramebuffer)id;
    uint64_t ivId = pInfo->attachmentCount > 0 ? (uint64_t)pInfo->pAttachments[0] : 0;
    g_icd.encoder.cmdCreateFramebuffer(1, id,
        (uint64_t)pInfo->renderPass, ivId, pInfo->width, pInfo->height);
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroyFramebuffer(VkDevice, VkFramebuffer v, const VkAllocationCallbacks*) {
    g_icd.encoder.cmdDestroyFramebuffer(1, (uint64_t)v);
}

static VkResult VKAPI_CALL icd_vkCreateCommandPool(
    VkDevice, const VkCommandPoolCreateInfo* pInfo, const VkAllocationCallbacks*, VkCommandPool* p)
{
    uint64_t id = g_icd.handles.alloc();
    *p = (VkCommandPool)id;
    g_icd.encoder.cmdCreateCommandPool(1, id, pInfo->flags, pInfo->queueFamilyIndex);
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroyCommandPool(VkDevice, VkCommandPool v, const VkAllocationCallbacks*) {
    g_icd.encoder.cmdDestroyCommandPool(1, (uint64_t)v);
}
static VkResult VKAPI_CALL icd_vkResetCommandPool(VkDevice, VkCommandPool, VkCommandPoolResetFlags) { return VK_SUCCESS; }

static VkResult VKAPI_CALL icd_vkAllocateCommandBuffers(
    VkDevice, const VkCommandBufferAllocateInfo* pInfo, VkCommandBuffer* pCBs)
{
    for (uint32_t i = 0; i < pInfo->commandBufferCount; i++) {
        uint64_t id = g_icd.handles.alloc();
        auto* h = reinterpret_cast<DispatchableHandle*>(makeDispatchable(id));
        pCBs[i] = reinterpret_cast<VkCommandBuffer>(h);
        fprintf(stderr, "[ICD] AllocCB: id=%llu handle=%p pool=%llu\n",
                (unsigned long long)id, (void*)h, (unsigned long long)(uint64_t)pInfo->commandPool);
        g_icd.encoder.cmdAllocateCommandBuffers(1, (uint64_t)pInfo->commandPool, id);
    }
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkFreeCommandBuffers(VkDevice, VkCommandPool, uint32_t count, const VkCommandBuffer* pCBs) {
    for (uint32_t i = 0; i < count; i++)
        if (pCBs[i]) delete reinterpret_cast<DispatchableHandle*>(pCBs[i]);
}

static VkResult VKAPI_CALL icd_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo*) {
    g_icd.wdCounters_[IcdState::WD_BEGIN_CB].fetch_add(1, std::memory_order_relaxed);
    // (R6) Propagate device-lost up the DXVK call stack. Watchdog may set
    // deviceLost_ when it detects a submit-starve deadlock (main thread spin
    // waiting on a condition that submit/queue can no longer satisfy).
    // Returning VK_ERROR_DEVICE_LOST from BeginCommandBuffer makes DXVK
    // surface DXGI_ERROR_DEVICE_REMOVED to the game, which can then reset.
    if (g_icd.deviceLost_.load(std::memory_order_acquire)) return VK_ERROR_DEVICE_LOST;
    uint64_t id = toId(cb);
    ENC_LOCK;
    g_icd.downloadCBs_.erase(id);
    g_icd.encoder.cmdBeginCommandBuffer(id);
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkEndCommandBuffer(VkCommandBuffer cb) {
    g_icd.wdCounters_[IcdState::WD_END_CB].fetch_add(1, std::memory_order_relaxed);
    if (g_icd.deviceLost_.load(std::memory_order_acquire)) return VK_ERROR_DEVICE_LOST;
    g_icd.encoder.cmdEndCommandBuffer(toId(cb));
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkResetCommandBuffer(VkCommandBuffer, VkCommandBufferResetFlags) { return VK_SUCCESS; }

// --- Command recording ---

static void VKAPI_CALL icd_vkCmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* pInfo, VkSubpassContents) {
    float cr = 0, cg = 0, cb_ = 0, ca = 1;
    if (pInfo->clearValueCount > 0) {
        cr = pInfo->pClearValues[0].color.float32[0];
        cg = pInfo->pClearValues[0].color.float32[1];
        cb_ = pInfo->pClearValues[0].color.float32[2];
        ca = pInfo->pClearValues[0].color.float32[3];
    }
    g_icd.encoder.cmdBeginRenderPass(toId(cb),
        (uint64_t)pInfo->renderPass, (uint64_t)pInfo->framebuffer,
        pInfo->renderArea.extent.width, pInfo->renderArea.extent.height,
        cr, cg, cb_, ca);
}

static void VKAPI_CALL icd_vkCmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo* pInfo, const VkSubpassBeginInfo*) {
    icd_vkCmdBeginRenderPass(cb, pInfo, VK_SUBPASS_CONTENTS_INLINE);
}

static void VKAPI_CALL icd_vkCmdEndRenderPass(VkCommandBuffer cb) {
    g_icd.encoder.cmdEndRenderPass(toId(cb));
}

static void VKAPI_CALL icd_vkCmdEndRenderPass2(VkCommandBuffer cb, const VkSubpassEndInfo*) {
    icd_vkCmdEndRenderPass(cb);
}

static void VKAPI_CALL icd_vkCmdNextSubpass(VkCommandBuffer, VkSubpassContents) {}
static void VKAPI_CALL icd_vkCmdNextSubpass2(VkCommandBuffer, const VkSubpassBeginInfo*, const VkSubpassEndInfo*) {}

static void VKAPI_CALL icd_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bindPoint, VkPipeline pipeline) {
    g_icd.encoder.cmdBindPipeline(toId(cb), static_cast<uint32_t>(bindPoint), (uint64_t)pipeline);
}

static void VKAPI_CALL icd_vkCmdSetViewport(VkCommandBuffer cb, uint32_t, uint32_t count, const VkViewport* vps) {
    if (count > 0) {
        g_icd.encoder.cmdSetViewport(toId(cb), vps[0].x, vps[0].y, vps[0].width, vps[0].height, vps[0].minDepth, vps[0].maxDepth);
    }
}

static void VKAPI_CALL icd_vkCmdSetScissor(VkCommandBuffer cb, uint32_t, uint32_t count, const VkRect2D* rects) {
    if (count > 0) {
        g_icd.encoder.cmdSetScissor(toId(cb), rects[0].offset.x, rects[0].offset.y, rects[0].extent.width, rects[0].extent.height);
    }
}

static void VKAPI_CALL icd_vkCmdDraw(VkCommandBuffer cb, uint32_t vertexCount, uint32_t instanceCount,
    uint32_t firstVertex, uint32_t firstInstance)
{
    ICD_TRACE("Draw");
    g_icd.encoder.cmdDraw(toId(cb), vertexCount, instanceCount, firstVertex, firstInstance);
}

// --- Sync ---

static VkResult VKAPI_CALL icd_vkCreateSemaphore(VkDevice, const VkSemaphoreCreateInfo* ci, const VkAllocationCallbacks*, VkSemaphore* p) {
    uint64_t id = g_icd.handles.alloc();
    *p = (VkSemaphore)id;
    const VkSemaphoreTypeCreateInfo* type = nullptr;
    for (auto* p = reinterpret_cast<const VkBaseInStructure*>(ci->pNext); p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO)
            type = reinterpret_cast<const VkSemaphoreTypeCreateInfo*>(p);
    g_icd.encoder.cmdCreateSemaphore(1, id, ci->flags,
        type && type->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE, type ? type->initialValue : 0);
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroySemaphore(VkDevice, VkSemaphore v, const VkAllocationCallbacks*) {
    g_icd.encoder.cmdDestroySemaphore(1, (uint64_t)v);
}

static VkResult VKAPI_CALL icd_vkCreateFence(VkDevice, const VkFenceCreateInfo* pInfo, const VkAllocationCallbacks*, VkFence* p) {
    uint64_t id = g_icd.handles.alloc();
    *p = (VkFence)id;
    g_icd.encoder.cmdCreateFence(1, id, pInfo ? pInfo->flags : 0);
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkDestroyFence(VkDevice, VkFence v, const VkAllocationCallbacks*) {
    g_icd.encoder.cmdDestroyFence(1, (uint64_t)v);
}
static VkResult VKAPI_CALL icd_vkWaitForFences(VkDevice, uint32_t count, const VkFence* p, VkBool32 waitAll, uint64_t timeout) {
    g_icd.wdCounters_[IcdState::WD_WAIT_FENCES].fetch_add(1, std::memory_order_relaxed);
    if (g_icd.deviceLost_.load(std::memory_order_acquire)) return VK_ERROR_DEVICE_LOST;
    // Encode WaitForFences to be included in the next QueuePresent batch.
    // Host handles actual GPU fence synchronization; guest fences are virtual.
    // Returning VK_SUCCESS immediately is safe: guest resources (encoder buffers)
    // are already in the TCP batch and the host processes them in order.
    if (count > 0 && p) {
        g_icd.encoder.cmdWaitForFences(1, count, reinterpret_cast<const uint64_t*>(p), waitAll, timeout);
    }
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkResetFences(VkDevice, uint32_t count, const VkFence* p) {
    g_icd.wdCounters_[IcdState::WD_RESET_FENCES].fetch_add(1, std::memory_order_relaxed);
    if (count > 0 && p) {
        g_icd.encoder.cmdResetFences(1, count, reinterpret_cast<const uint64_t*>(p));
    }
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkGetFenceStatus(VkDevice, VkFence) {
    g_icd.wdCounters_[IcdState::WD_GET_FENCE_STATUS].fetch_add(1, std::memory_order_relaxed);
    return VK_SUCCESS;
}

// --- Queue submit ---

// A loading screen may submit hundreds of MiB before the next Present.
// Send at a complete submit boundary so ordered upload commands cannot
// accumulate past the receiver limit. Leave space in a 16 MiB bulk slot.
static VkResult flushLargeSubmitLocked() {
    if(g_icd.videoEnabled){
        vt.watch+=g_icd.lastFlushUs_.load(std::memory_order_relaxed);++vt.submits;
    }
    if (g_icd.downloadSubmitted_) {
        auto start=rtNowUs();
        g_icd.downloadSubmitted_=false;
        uint32_t seq=g_icd.nextSeqId_;
        if (!g_icd.sendBatchLocked(false)) return VK_ERROR_DEVICE_LOST;
        std::unique_lock<std::mutex> lock(g_icd.downloadMutex_);
        if (!g_icd.downloadCV_.wait_for(lock,std::chrono::seconds(10),[seq]{
              return g_icd.deviceLost_ || g_icd.completedDownloadSeq_==seq;
        })) {
            lock.unlock();
            g_icd.triggerDeviceLost("staging download timeout");
            return VK_ERROR_DEVICE_LOST;
        }
        if(g_icd.videoEnabled){vt.download+=rtNowUs()-start;++vt.waits;}
        return g_icd.deviceLost_?VK_ERROR_DEVICE_LOST:VK_SUCCESS;
    }
    if (g_icd.encoder.size() >= (8u << 20) && !g_icd.sendBatchLocked(false))
        return VK_ERROR_DEVICE_LOST;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkQueueSubmit(VkQueue q, uint32_t count, const VkSubmitInfo* pSubmits, VkFence fence) {
    ICD_TRACE("QueueSubmit");
    g_icd.wdCounters_[IcdState::WD_QUEUE_SUBMIT].fetch_add(1, std::memory_order_relaxed);
    if (g_icd.deviceLost_.load(std::memory_order_acquire)) return VK_ERROR_DEVICE_LOST;
    // Hold encoder lock for the entire flush+submit sequence so all WriteMemory
    // commands appear before QueueSubmit in the stream, with no interleaving
    // from other DXVK threads.
    ENC_LOCK;
    uint64_t tFlush0 = rtNowUs();
    g_icd.flushMappedMemory();
    g_icd.lastFlushUs_.store(rtNowUs() - tFlush0, std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t cbCount = pSubmits[i].commandBufferCount;
        uint64_t waitValue = 0, signalValue = 0;
        for (auto* p = reinterpret_cast<const VkBaseInStructure*>(pSubmits[i].pNext); p; p = p->pNext) {
            if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
                auto* t = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(p);
                if (t->waitSemaphoreValueCount) waitValue = t->pWaitSemaphoreValues[0];
                if (t->signalSemaphoreValueCount) signalValue = t->pSignalSemaphoreValues[0];
            }
        }
        uint64_t waitSem = pSubmits[i].waitSemaphoreCount > 0 ? (uint64_t)pSubmits[i].pWaitSemaphores[0] : 0;
        uint64_t sigSem = pSubmits[i].signalSemaphoreCount > 0 ? (uint64_t)pSubmits[i].pSignalSemaphores[0] : 0;
        bool isLast = (i == count - 1);
        if (cbCount == 0) {
            // No command buffers — still need to forward semaphores and fence
            uint64_t f = isLast ? (uint64_t)fence : 0;
            if (waitSem || sigSem || f) {
                g_icd.encoder.cmdQueueSubmit(toId(q), 0, waitSem, sigSem, f, waitValue, signalValue);
            }
        } else {
            for (uint32_t j = 0; j < cbCount; j++) {
                uint64_t cbId = toId(pSubmits[i].pCommandBuffers[j]);
                uint64_t ws = (j == 0) ? waitSem : 0;
                uint64_t ss = (j == cbCount - 1) ? sigSem : 0;
                uint64_t f  = (isLast && j == cbCount - 1) ? (uint64_t)fence : 0;
                if (g_icd.downloadCBs_.count(cbId)) g_icd.downloadSubmitted_ = true;
                g_icd.encoder.cmdQueueSubmit(toId(q), cbId, ws, ss, f, ws ? waitValue : 0, ss ? signalValue : 0);
            }
        }
    }
    return flushLargeSubmitLocked();
}

static VkResult VKAPI_CALL icd_vkQueueSubmit2(VkQueue q, uint32_t count, const VkSubmitInfo2* pSubmits, VkFence fence) {
    g_icd.wdCounters_[IcdState::WD_QUEUE_SUBMIT2].fetch_add(1, std::memory_order_relaxed);
    if (g_icd.deviceLost_.load(std::memory_order_acquire)) return VK_ERROR_DEVICE_LOST;
    ENC_LOCK;
    uint64_t tFlush0 = rtNowUs();
    g_icd.flushMappedMemory();
    g_icd.lastFlushUs_.store(rtNowUs() - tFlush0, std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t cbCount = pSubmits[i].commandBufferInfoCount;
        uint64_t waitValue = pSubmits[i].waitSemaphoreInfoCount ? pSubmits[i].pWaitSemaphoreInfos[0].value : 0;
        uint64_t signalValue = pSubmits[i].signalSemaphoreInfoCount ? pSubmits[i].pSignalSemaphoreInfos[0].value : 0;
        uint64_t waitSem = pSubmits[i].waitSemaphoreInfoCount > 0 ? (uint64_t)pSubmits[i].pWaitSemaphoreInfos[0].semaphore : 0;
        uint64_t sigSem = pSubmits[i].signalSemaphoreInfoCount > 0 ? (uint64_t)pSubmits[i].pSignalSemaphoreInfos[0].semaphore : 0;
        if (waitSem > 10000 || sigSem > 10000) {
            // BAD SEM still logged — this catches real bugs
            icdDbg((std::string("QueueSubmit2 BAD SEM: waitSem=") + std::to_string(waitSem)
                + " sigSem=" + std::to_string(sigSem)
                + " sizeof(VkSemaphoreSubmitInfo)=" + std::to_string(sizeof(VkSemaphoreSubmitInfo))
                + " offsetof(sem)=" + std::to_string(offsetof(VkSemaphoreSubmitInfo, semaphore))).c_str());
        }
        bool isLast = (i == count - 1);
        if (cbCount == 0) {
            uint64_t f = isLast ? (uint64_t)fence : 0;
            if (waitSem || sigSem || f) {
                g_icd.encoder.cmdQueueSubmit(toId(q), 0, waitSem, sigSem, f, waitValue, signalValue);
            }
        } else {
            for (uint32_t j = 0; j < cbCount; j++) {
                uint64_t cbId = toId(pSubmits[i].pCommandBufferInfos[j].commandBuffer);
                uint64_t ws = (j == 0) ? waitSem : 0;
                uint64_t ss = (j == cbCount - 1) ? sigSem : 0;
                uint64_t f  = (isLast && j == cbCount - 1) ? (uint64_t)fence : 0;
                if (g_icd.downloadCBs_.count(cbId)) g_icd.downloadSubmitted_ = true;
                g_icd.encoder.cmdQueueSubmit(toId(q), cbId, ws, ss, f, ws ? waitValue : 0, ss ? signalValue : 0);
            }
        }
    }
    return flushLargeSubmitLocked();
}

static VkResult VKAPI_CALL icd_vkQueueWaitIdle(VkQueue) { return VK_SUCCESS; }

// --- Memory ---

static VkResult VKAPI_CALL icd_vkAllocateMemory(VkDevice, const VkMemoryAllocateInfo* pInfo, const VkAllocationCallbacks*, VkDeviceMemory* p) {
    ICD_TRACE1("AllocMem", pInfo->memoryTypeIndex);
    ENC_LOCK;
    uint64_t id = g_icd.handles.alloc();
    *p = (VkDeviceMemory)id;
    // Only allocate shadow buffer for HOST_VISIBLE memory (type index 1).
    // DEVICE_LOCAL (type 0) is GPU-only and never mapped — shadow would waste
    // precious address space, especially fatal for 32-bit processes (~2GB limit).
    VkDeviceSize allocSize = pInfo->allocationSize;
    void* shadow = nullptr;
    bool needsShadow = (pInfo->memoryTypeIndex != 0); // type 0 = DEVICE_LOCAL
    if (needsShadow) {
        // Try pool first — avoids VA fragmentation on 32-bit
        shadow = g_icd.shadowPool.alloc(allocSize);
        if (!shadow) {
            // Pool exhausted or unavailable — fallback to individual VirtualAlloc
            shadow = VirtualAlloc(nullptr, (SIZE_T)allocSize,
                MEM_COMMIT | MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
            if (!shadow) {
                shadow = VirtualAlloc(nullptr, (SIZE_T)allocSize,
                    MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            }
        }
        if (!shadow) {
            icdDbg(("[ICD] AllocateMemory FAILED: VirtualAlloc " + std::to_string(allocSize) + " bytes, mem=" + std::to_string(id)).c_str());
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }
    {
        std::lock_guard<std::timed_mutex> lock(g_icd.mappedMutex);
        g_icd.memoryShadows[id] = {shadow, allocSize};
    }
    g_icd.encoder.cmdAllocateMemory(1, id, pInfo->allocationSize, pInfo->memoryTypeIndex);

    return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkFreeMemory(VkDevice, VkDeviceMemory mem, const VkAllocationCallbacks*) {
    ICD_TRACE1("FreeMem", (uint32_t)(uint64_t)mem);
    g_icd.wdCounters_[IcdState::WD_FREE_MEM].fetch_add(1, std::memory_order_relaxed);
    ENC_LOCK;
    uint64_t id = (uint64_t)mem;
    // Free shadow buffer + remove mapped regions under lock
    {
        std::lock_guard<std::timed_mutex> lock(g_icd.mappedMutex);
        MappedOwnerScope _mlo(MM_FREE_MEM);
        auto it = g_icd.memoryShadows.find(id);
        if (it != g_icd.memoryShadows.end()) {
            if (it->second.ptr) {
                if (g_icd.shadowPool.contains(it->second.ptr)) {
                    g_icd.shadowPool.free(it->second.ptr, it->second.size);
                } else {
                    VirtualFree(it->second.ptr, 0, MEM_RELEASE);
                }
            }
            g_icd.memoryShadows.erase(it);
        }
        g_icd.mappedRegions.erase(
            std::remove_if(g_icd.mappedRegions.begin(), g_icd.mappedRegions.end(),
                            [id](const IcdState::MappedRegion& r) { return r.memoryId == id; }),
            g_icd.mappedRegions.end());
    }
    // Encoder call outside lock to avoid deadlock (encoder flush → flushMappedMemory → mappedMutex)
    g_icd.encoder.cmdFreeMemory(1, (uint64_t)mem);
}
static VkResult VKAPI_CALL icd_vkMapMemory(VkDevice, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags, void** ppData) {
    ICD_TRACE1("MapMem", (uint32_t)(uint64_t)memory);
    g_icd.wdCounters_[IcdState::WD_MAP_MEM].fetch_add(1, std::memory_order_relaxed);
    uint64_t memId = (uint64_t)memory;
    // Return a pointer into the per-memory shadow buffer (persistent mapping safe)
    std::lock_guard<std::timed_mutex> lock(g_icd.mappedMutex);
    MappedOwnerScope _mlo(MM_MAP_MEM);
    auto it = g_icd.memoryShadows.find(memId);
    if (it == g_icd.memoryShadows.end() || !it->second.ptr) {
        // Lazy shadow allocation: DEVICE_LOCAL memory may be mapped by DXVK
        // (e.g., for readback or staging). Allocate shadow on first map.
        if (it != g_icd.memoryShadows.end() && !it->second.ptr) {
            VkDeviceSize sz = it->second.size;
            void* shadow = VirtualAlloc(nullptr, (SIZE_T)sz,
                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (shadow) {
                it->second.ptr = shadow;
            } else {
                icdDbg(("[ICD] MapMemory: lazy VirtualAlloc FAILED " + std::to_string(sz) + " bytes, mem=" + std::to_string(memId)).c_str());
                return VK_ERROR_MEMORY_MAP_FAILED;
            }
        } else {
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
    }
    VkDeviceSize actualSize = (size == VK_WHOLE_SIZE) ? (it->second.size - offset) : size;
    *ppData = (uint8_t*)it->second.ptr + offset;
    g_icd.mappedRegions.push_back({memId, offset, actualSize, *ppData, false});
    // Always log MapMemory to track address space usage
    {
        static uint64_t totalShadowBytes = 0;
        // Count total on first few calls
        if (g_icd.mappedRegions.size() <= 3) {
            totalShadowBytes = 0;
            for (auto& [id, s] : g_icd.memoryShadows)
                if (s.ptr) totalShadowBytes += s.size;
        }
        icdDbg(("[ICD] MapMemory: mem=" + std::to_string(memId) + " off=" + std::to_string(offset) + " sz=" + std::to_string(actualSize) + " ptr=" + std::to_string((uintptr_t)*ppData) + " mapped=" + std::to_string(g_icd.mappedRegions.size()) + " totalShadow=" + std::to_string(totalShadowBytes/1024/1024) + "MB").c_str());
    }
    return VK_SUCCESS;
}
// vkMapMemory2 / vkMapMemory2KHR (Vulkan 1.4 / VK_KHR_map_memory2)
static VkResult VKAPI_CALL icd_vkMapMemory2(VkDevice dev, const void* pMemoryMapInfo, void** ppData) {
    // VkMemoryMapInfoKHR: sType, pNext, flags, memory, offset, size
    struct MemMapInfo { VkStructureType sType; const void* pNext; VkMemoryMapFlags flags; VkDeviceMemory memory; VkDeviceSize offset; VkDeviceSize size; };
    auto* info = static_cast<const MemMapInfo*>(pMemoryMapInfo);
    static int mm2Log = 0;
    if (mm2Log++ < 5) {
        icdDbg(("[ICD] MapMemory2: mem=" + std::to_string((uint64_t)info->memory)
                + " off=" + std::to_string(info->offset) + " sz=" + std::to_string(info->size)
                + " flags=" + std::to_string(info->flags)
                + " sizeof=" + std::to_string(sizeof(MemMapInfo))).c_str());
    }
    return icd_vkMapMemory(dev, info->memory, info->offset, info->size, info->flags, ppData);
}

static void VKAPI_CALL icd_vkUnmapMemory(VkDevice, VkDeviceMemory memory) {
    g_icd.wdCounters_[IcdState::WD_UNMAP_MEM].fetch_add(1, std::memory_order_relaxed);
    uint64_t memId = (uint64_t)memory;
    // Lock order: encoder.mutex_ -> mappedMutex (matches QueueSubmit/flushMappedMemory
    // and icd_vkFreeMemory). Reversing creates ABBA with QueueSubmit2 holding
    // encoder.mutex_ and waiting on mappedMutex while this path holds mappedMutex
    // and waits on encoder.mutex_ via cmdWriteMemory's ENC_GUARD.
    ENC_LOCK;
    // DXVK retires large staging allocations when the decoder changes.
    // Only the writes since the last submit are outstanding on watched
    // pool mappings. Re-sending the whole shadow can overwrite GPU data
    // and push an otherwise small batch past the bulk transport limit.
    bool flushed = false;
#if VBOXGPU_PERF_DIRTY_TRACK
    if (g_icd.videoWindowsEnabled) {
        auto it = g_icd.memoryShadows.find(memId);
        if (it != g_icd.memoryShadows.end() && it->second.ptr &&
            g_icd.shadowPool.contains(it->second.ptr) &&
            it->second.size <= VBOXGPU_DIRTY_TRACK_SIZE_LIMIT) {
            g_icd.flushMappedMemory();
            flushed = true;
        }
    }
#endif
    std::lock_guard<std::timed_mutex> lock(g_icd.mappedMutex);
    MappedOwnerScope _mlo(MM_UNMAP_MEM);
    for (auto it = g_icd.mappedRegions.begin(); it != g_icd.mappedRegions.end(); ++it) {
        if (it->memoryId == memId) {
            // Send shadow data to host before removing the mapping record
            // (shadow buffer itself stays alive in memoryShadows — not freed here)
            if (!flushed) g_icd.encoder.cmdWriteMemory(memId, it->offset, (uint32_t)it->size, it->ptr);
            g_icd.mappedRegions.erase(it);
            break;
        }
    }
}
static VkResult VKAPI_CALL icd_vkUnmapMemory2(VkDevice dev, const void* pMemoryUnmapInfo) {
    struct MemUnmapInfo { VkStructureType sType; const void* pNext; uint32_t flags; VkDeviceMemory memory; };
    auto* info = static_cast<const MemUnmapInfo*>(pMemoryUnmapInfo);
    icd_vkUnmapMemory(dev, info->memory);
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkBindBufferMemory(VkDevice, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize offset) {
    uint64_t bufId = (uint64_t)buf;
    {
        std::lock_guard<std::mutex> lock(g_icd.bufferBindingsMutex_);
        g_icd.bufferBindings[bufId] = {(uint64_t)mem, offset};
    }
    ENC_LOCK;
    g_icd.encoder.cmdBindBufferMemory(1, bufId, (uint64_t)mem, offset);
    // If buffer needs BDA, flush now so Host auto-generates BDA in the response.
    // GetBDA (called next by DXVK) will just wait for the cache to be populated.
    if (g_icd.bdaNeedBuffers_.erase(bufId) && !g_icd.sendBatchLocked(false))
        return VK_ERROR_DEVICE_LOST;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkBindImageMemory(VkDevice, VkImage img, VkDeviceMemory mem, VkDeviceSize offset) {
    g_icd.encoder.cmdBindImageMemory(1, (uint64_t)img, (uint64_t)mem, offset);
    return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkGetBufferMemoryRequirements(VkDevice, VkBuffer buf, VkMemoryRequirements* p) {
    uint64_t id = (uint64_t)buf;
    auto it = g_icd.bufferSizes.find(id);
    VkDeviceSize sz = (it != g_icd.bufferSizes.end()) ? it->second : 65536;
    // Align up to 256
    sz = (sz + 255) & ~(VkDeviceSize)255;
    p->size = sz; p->alignment = 256; p->memoryTypeBits = 0x3;
}
static void VKAPI_CALL icd_vkGetImageMemoryRequirements(VkDevice, VkImage img, VkMemoryRequirements* p) {
    ENC_LOCK;
    uint64_t id = (uint64_t)img;
    auto it = g_icd.imageRequirements.find(id);
    *p = it == g_icd.imageRequirements.end() ? VkMemoryRequirements{} : it->second;
}
static void VKAPI_CALL icd_vkGetBufferMemoryRequirements2(VkDevice, const VkBufferMemoryRequirementsInfo2* pInfo, VkMemoryRequirements2* p) {
    uint64_t id = pInfo ? (uint64_t)pInfo->buffer : 0;
    auto it = g_icd.bufferSizes.find(id);
    VkDeviceSize sz = (it != g_icd.bufferSizes.end()) ? it->second : 65536;
    sz = (sz + 255) & ~(VkDeviceSize)255;
    p->memoryRequirements.size = sz; p->memoryRequirements.alignment = 256; p->memoryRequirements.memoryTypeBits = 0x3;
}
static void VKAPI_CALL icd_vkGetImageMemoryRequirements2(VkDevice, const VkImageMemoryRequirementsInfo2* pInfo, VkMemoryRequirements2* p) {
    icd_vkGetImageMemoryRequirements(VK_NULL_HANDLE, pInfo->image, &p->memoryRequirements);
}
// Vulkan 1.3 / VK_KHR_maintenance4: query memory requirements without creating objects.
// DXVK calls this at init to probe which memory types support each buffer usage flag.
// Returning valid results enables DXVK's global buffer sub-allocation (critical for perf).
static void VKAPI_CALL icd_vkGetDeviceBufferMemoryRequirements(VkDevice, const VkDeviceBufferMemoryRequirements* pInfo, VkMemoryRequirements2* p) {
    VkDeviceSize sz = pInfo->pCreateInfo->size;
    sz = (sz + 255) & ~(VkDeviceSize)255;
    p->sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
    p->memoryRequirements.size = sz;
    p->memoryRequirements.alignment = 256;
    p->memoryRequirements.memoryTypeBits = 0x3;
}
// Forward declarations for formatBpp/formatBlockSize (defined in CBI section below)
static uint32_t formatBpp(VkFormat fmt);
static uint32_t formatBlockSize(VkFormat fmt);

// Only the fields supported by cmdCreateImage go on the wire. The host builds
// the same VkImageCreateInfo for both paths, including its mutable-format flag.
// Caller holds encoder.mutex_ throughout. recvLoop never needs it.
// Private, optional DXVK bridge. Frame writes follow all earlier Vulkan submissions.
extern "C" __declspec(dllexport) HRESULT WINAPI VBoxVideo1(void* bytes,uint32_t length,vdv::Result* out) {
    ENC_LOCK;
    if(!g_icd.videoEnabled || g_icd.deviceLost_)return E_NOTIMPL;
    if(!bytes || !out || length<sizeof(vdv::Header) || length>vdv::maxPacket)return E_INVALIDARG;
    vdv::Header h;
    memcpy(&h,bytes,sizeof(h));
    if(h.magic!=vdv::tag || h.op>vdv::drain)return E_INVALIDARG;
    auto start=rtNowUs();
    h.serial=++g_icd.querySerial_;
    memcpy(bytes,&h,sizeof(h));
    if((h.op==vdv::frame || h.op==vdv::promote || h.op==vdv::release || h.op==vdv::acquire || h.op==vdv::drain) && g_icd.encoder.size() && !g_icd.sendBatchLocked(false))return E_FAIL;
    if(!g_icd.transport.send(static_cast<const uint8_t*>(bytes),length)){
        g_icd.triggerDeviceLost("video send failed");return E_FAIL;
    }
    std::unique_lock<std::mutex> lock(g_icd.allocMutex_);
    if(!g_icd.allocCV_.wait_for(lock,std::chrono::seconds(10),[&]{
        return g_icd.deviceLost_ || g_icd.videoReply_.serial==h.serial;
    }) || g_icd.deviceLost_){
        lock.unlock();g_icd.triggerDeviceLost("video timeout");return E_FAIL;
    }
    *out=g_icd.videoReply_;
    lock.unlock();
    auto end=rtNowUs();
    vt.rpc[h.op]+=end-start;
    ++vt.calls[h.op];
    vt.report(end);
    return out->status;
}

static VkResult queryImageLocked(const VkImageCreateInfo& ci, VkMemoryRequirements& req) {
    req = {};
    if (g_icd.deviceLost_) return VK_ERROR_DEVICE_LOST;
    const auto& e = ci.extent;
    bridge::ImageQuery q{bridge::queryImage, ++g_icd.querySerial_,
        uint32_t(ci.imageType), uint32_t(ci.format), e.width, e.height, e.depth,
        ci.mipLevels, ci.arrayLayers, uint32_t(ci.samples), uint32_t(ci.tiling), ci.usage, ci.flags};
    std::array<uint32_t, 11> key;
    static_assert(sizeof(key) == sizeof(q) - offsetof(bridge::ImageQuery, type));
    memcpy(key.data(), &q.type, sizeof(key));
    auto hit = g_icd.imageCache.find(key);
    if (hit != g_icd.imageCache.end()) {
        req = hit->second;
        return VK_SUCCESS;
    }
    if (!g_icd.transport.send(reinterpret_cast<const uint8_t*>(&q), sizeof(q))) {
        g_icd.triggerDeviceLost("image requirements send failed");
        return VK_ERROR_DEVICE_LOST;
    }
    std::unique_lock<std::mutex> lock(g_icd.allocMutex_);
    bool ready = g_icd.allocCV_.wait_for(lock, std::chrono::seconds(10), [&] {
        return g_icd.deviceLost_ || g_icd.imageReply_.serial == q.serial;
    });
    const auto reply = g_icd.imageReply_;
    lock.unlock();
    if (!ready || g_icd.deviceLost_ || reply.magic != bridge::queryImage ||
        (reply.result == VK_SUCCESS && (!reply.size || !reply.alignment || !reply.types))) {
        g_icd.triggerDeviceLost("missing or invalid image requirements");
        return VK_ERROR_DEVICE_LOST;
    }
    if (reply.result != VK_SUCCESS) return static_cast<VkResult>(reply.result);
    req = {reply.size, reply.alignment, reply.types};
    if (g_icd.imageCache.size() >= 4096) g_icd.imageCache.clear();
    g_icd.imageCache.emplace(key, req);
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkGetDeviceImageMemoryRequirements(VkDevice, const VkDeviceImageMemoryRequirements* info, VkMemoryRequirements2* p) {
    ENC_LOCK;
    queryImageLocked(*info->pCreateInfo, p->memoryRequirements);
}

// --- Buffer / Image creation ---

static VkResult VKAPI_CALL icd_vkCreateBuffer(VkDevice, const VkBufferCreateInfo* pInfo, const VkAllocationCallbacks*, VkBuffer* p) {
    ICD_TRACE("CreateBuf");
    ENC_LOCK;
    uint64_t id = g_icd.handles.alloc();
    *p = (VkBuffer)id;
    g_icd.bufferSizes[id] = pInfo->size;
    g_icd.encoder.cmdCreateBuffer(1, id, pInfo);
    // Track buffers that need BDA — BindBufferMemory will flush immediately
    if (pInfo->usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)
        g_icd.bdaNeedBuffers_.insert(id);
    return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkDestroyBuffer(VkDevice, VkBuffer v, const VkAllocationCallbacks*) {
    ENC_LOCK;
    uint64_t id = (uint64_t)v;
    { std::lock_guard<std::mutex> lk(g_icd.bdaMutex_); g_icd.bdaCache.erase(id); }
    g_icd.bdaNeedBuffers_.erase(id);
    {
        std::lock_guard<std::mutex> lock(g_icd.bufferBindingsMutex_);
        g_icd.bufferBindings.erase(id);
    }
    g_icd.bufferSizes.erase(id);
    { std::lock_guard<std::mutex> lk(g_icd.bdaMutex_); g_icd.bdaRecorded_.erase(id); }
    g_icd.encoder.cmdDestroyBuffer(1, id);
}

static VkResult VKAPI_CALL icd_vkCreateImage(VkDevice, const VkImageCreateInfo* pInfo, const VkAllocationCallbacks*, VkImage* p) {
    ICD_TRACE("CreateImg");
    ENC_LOCK;
    *p = VK_NULL_HANDLE;
    VkMemoryRequirements req;
    VkResult result = queryImageLocked(*pInfo, req);
    if (result != VK_SUCCESS) return result;
    uint64_t id = g_icd.handles.alloc();
    *p = (VkImage)id;
    g_icd.imageFormats[id] = pInfo->format;
    g_icd.imageRequirements[id] = req;
    g_icd.encoder.cmdCreateImage(1, id,
        pInfo->imageType, pInfo->format,
        pInfo->extent.width, pInfo->extent.height, pInfo->extent.depth,
        pInfo->mipLevels, pInfo->arrayLayers, pInfo->samples,
        pInfo->tiling, pInfo->usage, pInfo->flags);

    return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkDestroyImage(VkDevice, VkImage v, const VkAllocationCallbacks*) {
    ENC_LOCK;
    g_icd.imageFormats.erase((uint64_t)v);
    g_icd.imageRequirements.erase((uint64_t)v);
    g_icd.encoder.cmdDestroyImage(1, (uint64_t)v);
}

// --- Sampler / Descriptor ---

static VkResult VKAPI_CALL icd_vkCreateSampler(VkDevice, const VkSamplerCreateInfo* pInfo, const VkAllocationCallbacks*, VkSampler* p) {
    uint64_t id = g_icd.handles.alloc();
    *p = (VkSampler)id;
    g_icd.encoder.cmdCreateSampler(1, id, pInfo);
    return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkDestroySampler(VkDevice, VkSampler v, const VkAllocationCallbacks*) {
    g_icd.encoder.cmdDestroySampler(1, (uint64_t)v);
}

static VkResult VKAPI_CALL icd_vkCreateDescriptorSetLayout(
    VkDevice, const VkDescriptorSetLayoutCreateInfo* pInfo,
    const VkAllocationCallbacks*, VkDescriptorSetLayout* p)
{
    uint64_t id = g_icd.handles.alloc();
    *p = (VkDescriptorSetLayout)id;
    const VkDescriptorBindingFlags* flags = nullptr;
    for (auto* p = reinterpret_cast<const VkBaseInStructure*>(pInfo->pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) {
            auto* f = reinterpret_cast<const VkDescriptorSetLayoutBindingFlagsCreateInfo*>(p);
            if (f->bindingCount == pInfo->bindingCount) flags = f->pBindingFlags;
        }
    }
    g_icd.encoder.cmdCreateDescriptorSetLayout(1, id,
        pInfo->bindingCount, pInfo->pBindings, pInfo->flags, flags);
    return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkDestroyDescriptorSetLayout(VkDevice, VkDescriptorSetLayout v, const VkAllocationCallbacks*) {
    g_icd.encoder.cmdDestroyDescriptorSetLayout(1, (uint64_t)v);
}

static VkResult VKAPI_CALL icd_vkCreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo* pInfo, const VkAllocationCallbacks*, VkDescriptorPool* p) {
    uint64_t id = g_icd.handles.alloc();
    *p = (VkDescriptorPool)id;
    ENC_LOCK;
    g_icd.descriptorPoolOwners_.emplace(id, toId(device));
    // Disabled for general Vulkan apps: reserving extra sets changes pool pressure.
    const char* batch = getenv("VBOXGPU_DXVK_BATCH");
    auto sets = pInfo->maxSets;
    const auto* sizes = pInfo->pPoolSizes;
    std::vector<VkDescriptorPoolSize> backing;
    if (batch && !strcmp(batch, "1") && !pInfo->flags && !pInfo->pNext &&
        sets == 1024 && pInfo->poolSizeCount == 6 &&
        std::all_of(sizes, sizes + 6, [](const auto& s) { return s.descriptorCount <= 4096; })) {
        // DXVK uses these pools until allocation fails. Back more layouts without
        // multiplying per-draw network waits. Reset still invalidates every set.
        backing.assign(sizes, sizes + 6);
        for (auto& entry : backing) entry.descriptorCount *= 8;
        sizes = backing.data();
        sets *= 8;
    }
    if (batch && !strcmp(batch, "1") && !pInfo->flags && !pInfo->pNext && sets >= 512)
        g_icd.batchPools[id].capacity = sets;
    g_icd.encoder.cmdCreateDescriptorPool(1, id, pInfo->flags, sets, pInfo->poolSizeCount, sizes);
    return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkDestroyDescriptorPool(VkDevice, VkDescriptorPool v, const VkAllocationCallbacks*) {
    uint64_t poolId = (uint64_t)v;
    ENC_LOCK;
    g_icd.batchPools.erase(poolId);
    g_icd.descriptorPoolOwners_.erase(poolId);
    {
        // Pool destruction invalidates all sets allocated from it. Clear the
        // diagnostic map to avoid unbounded growth over a long session.
        // Over-broad (also clears entries from other pools) but simpler than
        // a side setId→poolId map; diag accuracy is non-critical.
        std::lock_guard<std::mutex> lock(g_icd.descSetSeenMutex_);
        g_icd.descSetLastSeen_.clear();
    }
    g_icd.encoder.cmdDestroyDescriptorPool(1, poolId);
}
static VkResult VKAPI_CALL icd_vkResetDescriptorPool(VkDevice, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags) {
    ENC_LOCK;
    auto it = g_icd.batchPools.find((uint64_t)pool);
    if (it != g_icd.batchPools.end()) {
        it->second.layouts.clear();
        it->second.exhaustedBatch = false;
        it->second.used = 0;
    }
    g_icd.encoder.cmdBridgeResetDescriptorPool((uint64_t)pool, (uint32_t)flags);
    {
        // Same as DestroyDescriptorPool — sets are invalidated.
        std::lock_guard<std::mutex> lock(g_icd.descSetSeenMutex_);
        g_icd.descSetLastSeen_.clear();
    }
    return VK_SUCCESS;
}

static VkResult requestSetsLocked(const VkDescriptorSetAllocateInfo* pInfo, VkDescriptorSet* p) {
    const uint32_t count = pInfo->descriptorSetCount;
    if (!count) return VK_ERROR_INITIALIZATION_FAILED;
    std::fill_n(p, count, VK_NULL_HANDLE);
    if (g_icd.deviceLost_) return VK_ERROR_DEVICE_LOST;
    std::vector<uint64_t> layoutIds(count), setIds(count);
    for (uint32_t i = 0; i < count; i++) {
        setIds[i] = g_icd.handles.alloc();
        layoutIds[i] = (uint64_t)pInfo->pSetLayouts[i];
    }
    // The caller holds ENC_LOCK. No virtual handle escapes before success.
    g_icd.encoder.cmdAllocateDescriptorSets(1, (uint64_t)pInfo->descriptorPool,
        count, layoutIds.data(), setIds.data());
    if (!g_icd.sendBatchLocked(false, setIds.front())) return VK_ERROR_DEVICE_LOST;
    std::unique_lock<std::mutex> lock(g_icd.allocMutex_);
    bool ready = g_icd.allocCV_.wait_for(lock, std::chrono::seconds(10), [&] {
        return g_icd.deviceLost_ || g_icd.allocReply_.firstSet == setIds.front();
    });
    if (!ready || g_icd.deviceLost_) {
        lock.unlock();
        g_icd.triggerDeviceLost("descriptor allocation response timeout or disconnect");
        return VK_ERROR_DEVICE_LOST;
    }
    VkResult result = static_cast<VkResult>(g_icd.allocReply_.result);
    if (result == VK_SUCCESS)
        for (uint32_t i = 0; i < count; ++i) p[i] = (VkDescriptorSet)setIds[i];
    return result;
}
static VkResult VKAPI_CALL icd_vkAllocateDescriptorSets(VkDevice, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* out) {
    ENC_LOCK;
    auto it = g_icd.batchPools.find((uint64_t)info->descriptorPool);
    if (it == g_icd.batchPools.end()) return requestSetsLocked(info, out);
    auto& pool = it->second;
    if (info->descriptorSetCount != 1 || info->pNext) {
        pool.exhaustedBatch = true;
        return requestSetsLocked(info, out);
    }
    *out = VK_NULL_HANDLE;
    if (g_icd.deviceLost_) return VK_ERROR_DEVICE_LOST;
    auto& batch = pool.layouts[(uint64_t)*info->pSetLayouts];
    if (batch.spare.empty()) {
        if (pool.used == pool.capacity) return VK_ERROR_OUT_OF_POOL_MEMORY;
        uint32_t count = pool.exhaustedBatch ? 1u : std::min(pool.capacity - pool.used, batch.next);
        VkDescriptorSetLayout layouts[256];
        std::fill_n(layouts, count, *info->pSetLayouts);
        auto many = *info;
        many.pSetLayouts = layouts;
        many.descriptorSetCount = count;
        batch.spare.resize(count);
        VkResult result = requestSetsLocked(&many, batch.spare.data());
        if (result != VK_SUCCESS) {
            batch.spare.clear();
            if (count == 1 || (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL))
                return result;
            // Never repeat a failed speculative allocation on this pool.
            pool.exhaustedBatch = true;
            result = requestSetsLocked(info, out);
            if (result == VK_SUCCESS) ++pool.used;
            return result;
        }
        pool.used += count;
        batch.next = std::min(256u, batch.next * 4);
    }
    *out = batch.spare.back();
    batch.spare.pop_back();
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkFreeDescriptorSets(VkDevice, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet* pSets) {
    if (count > 0 && pSets) {
        std::vector<uint64_t> setIds(count);
        for (uint32_t i = 0; i < count; i++)
            setIds[i] = (uint64_t)pSets[i];
        // Erase in its own scope (released before ENC_LOCK) so we never hold
        // descSetSeenMutex_ + encoder.mutex_ together. The DIAG path takes
        // them in order encoder→descSeen; this path takes only one at a time.
        {
            std::lock_guard<std::mutex> lock(g_icd.descSetSeenMutex_);
            for (uint32_t i = 0; i < count; i++)
                g_icd.descSetLastSeen_.erase(setIds[i]);
        }
        ENC_LOCK;
        g_icd.encoder.cmdBridgeFreeDescriptorSets((uint64_t)pool, count, setIds.data());
    }
    return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkUpdateDescriptorSets(VkDevice, uint32_t writeCount, const VkWriteDescriptorSet* pWrites, uint32_t, const VkCopyDescriptorSet*) {
    g_icd.wdCounters_[IcdState::WD_UPDATE_DESC_SETS].fetch_add(1, std::memory_order_relaxed);
    if (writeCount > 0 && pWrites) {
        // AUDIT: check for texel buffer views and other missing descriptor types
        for (uint32_t i = 0; i < writeCount; i++) {
            uint32_t dt = pWrites[i].descriptorType;
            if (dt == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || dt == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
                static int texelLog = 0;
                if (texelLog++ < 10)
                    icdDbg(("[ICD] *** TEXEL BUFFER VIEW descriptor! type=" + std::to_string(dt)
                            + " count=" + std::to_string(pWrites[i].descriptorCount)
                            + " binding=" + std::to_string(pWrites[i].dstBinding)).c_str());
            }
            if (dt == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
                static int storImgLog = 0;
                if (storImgLog++ < 10)
                    icdDbg(("[ICD] *** STORAGE IMAGE descriptor! binding=" + std::to_string(pWrites[i].dstBinding)).c_str());
            }
        }
        // Flush buffer data for any buffer descriptors before encoding
        for (uint32_t i = 0; i < writeCount; i++) {
            if (pWrites[i].pBufferInfo) {
                for (uint32_t j = 0; j < pWrites[i].descriptorCount; j++) {
                    auto& bi = pWrites[i].pBufferInfo[j];
                    if (bi.buffer)
                        g_icd.flushBufferRange((uint64_t)bi.buffer, bi.offset, bi.range);
                }
            }
        }
        g_icd.encoder.cmdUpdateDescriptorSets(1, writeCount, pWrites);
    }
}

// --- Pipeline cache ---

static VkResult VKAPI_CALL icd_vkCreatePipelineCache(VkDevice, const VkPipelineCacheCreateInfo*, const VkAllocationCallbacks*, VkPipelineCache* p) {
    *p = (VkPipelineCache)g_icd.handles.alloc(); return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkDestroyPipelineCache(VkDevice, VkPipelineCache, const VkAllocationCallbacks*) {}

// --- Various command stubs ---

static void VKAPI_CALL icd_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bindPoint, VkPipelineLayout layout,
    uint32_t firstSet, uint32_t setCount, const VkDescriptorSet* pSets, uint32_t dynOffCount, const uint32_t* pDynOff) {
    std::vector<uint64_t> setIds(setCount);
    for (uint32_t i = 0; i < setCount; i++)
        setIds[i] = (uint64_t)pSets[i];
    {
        // Diagnostic last-use stamp; concurrent BindDescriptorSets calls from
        // DXVK threads serialize through descSetSeenMutex_.
        std::lock_guard<std::mutex> lock(g_icd.descSetSeenMutex_);
        uint32_t seq = g_icd.nextSeqId_;
        for (uint32_t i = 0; i < setCount; i++)
            g_icd.descSetLastSeen_[setIds[i]] = seq;
    }
    g_icd.encoder.cmdBindDescriptorSets(toId(cb), bindPoint, (uint64_t)layout,
        firstSet, setCount, setIds.data(), dynOffCount, pDynOff);
}
static void VKAPI_CALL icd_vkCmdBindVertexBuffers(VkCommandBuffer cb, uint32_t firstBinding, uint32_t bindingCount,
    const VkBuffer* pBuffers, const VkDeviceSize* pOffsets) {
    std::vector<uint64_t> ids(bindingCount), offs(bindingCount);
    for (uint32_t i = 0; i < bindingCount; i++) {
        ids[i] = (uint64_t)pBuffers[i]; offs[i] = pOffsets[i];
    }
    // No explicit flush: dirty tracking (GetWriteWatch in flushMappedMemory at QueueSubmit time)
    // captures all writes. WriteMemory is sent before BatchSubmit, so GPU reads correct data.
    g_icd.encoder.cmdBindVertexBuffers(toId(cb), firstBinding, bindingCount,
        ids.data(), offs.data(), nullptr, nullptr);
}
static void VKAPI_CALL icd_vkCmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize offset, VkIndexType indexType) {
    // No explicit flush: dirty tracking handles this.
    g_icd.encoder.cmdBindIndexBuffer(toId(cb), (uint64_t)buf, offset, indexType);
}
static void VKAPI_CALL icd_vkCmdBindIndexBuffer2(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize offset, VkDeviceSize size, VkIndexType indexType) {
    // No explicit flush: dirty tracking handles this.
    g_icd.encoder.cmdBindIndexBuffer(toId(cb), (uint64_t)buf, offset, indexType);
}
static void VKAPI_CALL icd_vkCmdDrawIndexed(VkCommandBuffer cb, uint32_t indexCount, uint32_t instanceCount,
    uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance) {
    ICD_TRACE("DrawIdx");
    g_icd.encoder.cmdDrawIndexed(toId(cb), indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}
static void VKAPI_CALL icd_vkCmdCopyBuffer(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t regionCount, const VkBufferCopy* pRegions) {
    // Flush source buffer memory for each region (staging buffer data → host)
    for (uint32_t i = 0; i < regionCount; i++)
        g_icd.flushBufferRange((uint64_t)src, pRegions[i].srcOffset, pRegions[i].size);
    std::vector<uint64_t> srcOffs(regionCount), dstOffs(regionCount), sizes(regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        srcOffs[i] = pRegions[i].srcOffset; dstOffs[i] = pRegions[i].dstOffset; sizes[i] = pRegions[i].size;
    }
    g_icd.encoder.cmdCopyBuffer(toId(cb), (uint64_t)src, (uint64_t)dst, regionCount,
        srcOffs.data(), dstOffs.data(), sizes.data());
}
// Vulkan 1.3 vkCmdCopyBuffer2 — wraps to cmdCopyBuffer
static void VKAPI_CALL icd_vkCmdCopyBuffer2(VkCommandBuffer cb, const void* pCopyInfo) {
    struct CopyBufferInfo2 {
        VkStructureType sType; const void* pNext;
        VkBuffer srcBuffer, dstBuffer;
        uint32_t regionCount;
        const VkBufferCopy2* pRegions;
    };
    auto* info = static_cast<const CopyBufferInfo2*>(pCopyInfo);
    // Flush source buffer memory for each region
    for (uint32_t i = 0; i < info->regionCount; i++)
        g_icd.flushBufferRange((uint64_t)info->srcBuffer, info->pRegions[i].srcOffset, info->pRegions[i].size);
    std::vector<uint64_t> srcOffs(info->regionCount), dstOffs(info->regionCount), sizes(info->regionCount);
    for (uint32_t i = 0; i < info->regionCount; i++) {
        srcOffs[i] = info->pRegions[i].srcOffset;
        dstOffs[i] = info->pRegions[i].dstOffset;
        sizes[i] = info->pRegions[i].size;
    }
    g_icd.encoder.cmdCopyBuffer(toId(cb), (uint64_t)info->srcBuffer, (uint64_t)info->dstBuffer,
        info->regionCount, srcOffs.data(), dstOffs.data(), sizes.data());
}
// Vulkan 1.3 vkCmdCopyBufferToImage2 — wraps to cmdCopyBufferToImage

// Returns bytes per texel for common formats; 0 = unknown (caller should fall back).
static uint32_t formatBpp(VkFormat fmt) {
    switch (fmt) {
    // Alpha-only glyph atlases need the same inline upload snapshot as R8.
    // SDK 1.3.216 predates VK_KHR_maintenance5 (VK_FORMAT_A8_UNORM_KHR).
    case static_cast<VkFormat>(1000470001):
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R8_UINT:  case VK_FORMAT_R8_SINT:
    case VK_FORMAT_R8_SRGB:
        return 1;
    // 2 bpp
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8G8_UINT:  case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R8G8_SRGB:
    case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_D16_UNORM:
        return 2;
    // 3 bpp
    case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_B8G8R8_UNORM:
    case VK_FORMAT_R8G8B8_SRGB:  case VK_FORMAT_B8G8R8_SRGB:
        return 3;
    // 4 bpp
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:  case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
    case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT:
    case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        return 4;
    // 5 bpp (stored as 8 by most GPUs — report 8 for safety)
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return 8;
    // 8 bpp
    case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_UINT:  case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32_UINT:
        return 8;
    // 12 bpp
    case VK_FORMAT_R32G32B32_SFLOAT: case VK_FORMAT_R32G32B32_UINT:
        return 12;
    // 16 bpp
    case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_UINT:
        return 16;
    default:
        // Extension/unknown formats: return 0 so CBI falls back to non-inline path.
        // Inline path needs exact BPP; wrong BPP (e.g. 4 for 2-bpp A1B5G5R5) corrupts
        // texture data and causes video textures to render black.
        return 0;
    }
}

// For block-compressed formats: returns block size in bytes (0 = not BC).
// BC formats use 4x4 texel blocks; buffer layout uses block counts, not pixel counts.
static uint32_t formatBlockSize(VkFormat fmt) {
    switch (fmt) {
    // 8 bytes per 4x4 block
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
    case VK_FORMAT_BC4_UNORM_BLOCK: case VK_FORMAT_BC4_SNORM_BLOCK:
        return 8;
    // 16 bytes per 4x4 block
    case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK:
    case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK:
    case VK_FORMAT_BC5_UNORM_BLOCK: case VK_FORMAT_BC5_SNORM_BLOCK:
    case VK_FORMAT_BC6H_UFLOAT_BLOCK: case VK_FORMAT_BC6H_SFLOAT_BLOCK:
    case VK_FORMAT_BC7_UNORM_BLOCK: case VK_FORMAT_BC7_SRGB_BLOCK:
        return 16;
    default:
        return 0;
    }
}

// Helper: gather pixel data from mapped buffer memory for inline CopyBufToImg.
// Returns the contiguous data span [minOff, maxEnd) and adjusts bufOffsets to be relative to 0.
// bRL[i]: bufferRowLength (0 = tight), bIH[i]: bufferImageHeight (0 = tight).
// bpp: bytes/texel (non-BC) or 0 (unknown). blockSize: bytes/block for BC formats (0 = non-BC).
static std::vector<uint8_t> gatherCopySourceData(uint64_t bufId, uint32_t regionCount,
    uint32_t* bufOffsets, const uint32_t* extW, const uint32_t* extH, const uint32_t* extD,
    const uint32_t* bRL, const uint32_t* bIH, uint32_t bpp, uint32_t blockSize) {
    ENC_LOCK;
    if (bpp == 0 && blockSize == 0) {
        static int miss1 = 0; if (miss1++ < 5) icdDbg("[ICD] gatherCopy FAIL: unknown format");
        return {};
    }
    // Snapshot binding under bufferBindingsMutex_ — concurrent BindBufferMemory
    // from another DXVK thread can rehash and invalidate iterators (crash dump
    // 0509_073429 was here, reading 0xdddd...dddd dangling bucket).
    uint64_t memId = 0;
    VkDeviceSize memBase = 0;
    {
        std::lock_guard<std::mutex> lock(g_icd.bufferBindingsMutex_);
        auto bit = g_icd.bufferBindings.find(bufId);
        if (bit == g_icd.bufferBindings.end()) {
            static int miss2 = 0; if (miss2++ < 5)
                icdDbg(("[ICD] gatherCopy FAIL: buf " + std::to_string(bufId) + " no binding").c_str());
            return {};
        }
        memId = bit->second.memoryId;
        memBase = bit->second.memoryOffset;
    }
    auto sit = g_icd.memoryShadows.find(memId);
    if (sit == g_icd.memoryShadows.end() || !sit->second.ptr) {
        static int miss3 = 0; if (miss3++ < 5)
            icdDbg(("[ICD] gatherCopy FAIL: mem " + std::to_string(memId) + " no shadow").c_str());
        return {};
    }

    // Find span [minOff, maxEnd) across all regions
    uint32_t minOff = UINT32_MAX, maxEnd = 0;
    for (uint32_t i = 0; i < regionCount; i++) {
        uint32_t regSize;
        if (blockSize != 0) {
            // BC format: 4x4 blocks. bufferRowLength/bufferImageHeight are in texels.
            uint32_t bw = (bRL[i] != 0 ? bRL[i] : extW[i]);
            uint32_t bh = (bIH[i] != 0 ? bIH[i] : extH[i]);
            uint32_t blocksPerRow = (bw + 3) / 4;
            uint32_t blockRows    = (bh + 3) / 4;
            regSize = blocksPerRow * blockRows * blockSize * extD[i];
        } else {
            uint32_t rowPitch = (bRL[i] != 0 ? bRL[i] : extW[i]) * bpp;
            uint32_t imgH     = (bIH[i] != 0 ? bIH[i] : extH[i]);
            regSize = rowPitch * imgH * extD[i];
        }
        if (bufOffsets[i] < minOff) minOff = bufOffsets[i];
        uint32_t end = bufOffsets[i] + regSize;
        if (end > maxEnd) maxEnd = end;
    }
    if (minOff >= maxEnd) return {};
    uint32_t spanSize = maxEnd - minOff;

    // Copy from shadow memory
    const uint8_t* shadowBase = (const uint8_t*)sit->second.ptr;
    VkDeviceSize srcOff = memBase + minOff;
    if (srcOff + spanSize > sit->second.size) {
        static int miss4 = 0; if (miss4++ < 5)
            icdDbg(("[ICD] gatherCopy FAIL: OOB srcOff=" + std::to_string(srcOff)
                    + " span=" + std::to_string(spanSize) + " shadowSz=" + std::to_string(sit->second.size)).c_str());
        return {};
    }
    std::vector<uint8_t> data(spanSize);
    memcpy(data.data(), shadowBase + srcOff, spanSize);

    // Rebase bufOffsets relative to 0
    for (uint32_t i = 0; i < regionCount; i++)
        bufOffsets[i] -= minOff;
    return data;
}

static void VKAPI_CALL icd_vkCmdCopyBufferToImage2(VkCommandBuffer cb, const void* pCopyInfo) {
    struct CopyBufToImgInfo2 {
        VkStructureType sType; const void* pNext;
        VkBuffer srcBuffer; VkImage dstImage; VkImageLayout dstImageLayout;
        uint32_t regionCount;
        const VkBufferImageCopy2* pRegions;
    };
    auto* info = static_cast<const CopyBufToImgInfo2*>(pCopyInfo);
    {
        static int cbi2all = 0;
        if (cbi2all++ < 30)
            icdDbg(("[ICD] CBI2-ALL: dst=" + std::to_string((uint64_t)info->dstImage)
                    + " regions=" + std::to_string(info->regionCount)
                    + " " + std::to_string(info->pRegions[0].imageExtent.width)
                    + "x" + std::to_string(info->pRegions[0].imageExtent.height)).c_str());
    }
    std::vector<uint32_t> bOff(info->regionCount), bRL(info->regionCount), bIH(info->regionCount);
    std::vector<uint32_t> iAsp(info->regionCount), iMip(info->regionCount), iBL(info->regionCount), iLC(info->regionCount);
    std::vector<int32_t> iOX(info->regionCount), iOY(info->regionCount), iOZ(info->regionCount);
    std::vector<uint32_t> iEW(info->regionCount), iEH(info->regionCount), iED(info->regionCount);
    for (uint32_t i = 0; i < info->regionCount; i++) {
        bOff[i] = (uint32_t)info->pRegions[i].bufferOffset; bRL[i] = info->pRegions[i].bufferRowLength; bIH[i] = info->pRegions[i].bufferImageHeight;
        iAsp[i] = info->pRegions[i].imageSubresource.aspectMask; iMip[i] = info->pRegions[i].imageSubresource.mipLevel;
        iBL[i] = info->pRegions[i].imageSubresource.baseArrayLayer; iLC[i] = info->pRegions[i].imageSubresource.layerCount;
        iOX[i] = info->pRegions[i].imageOffset.x; iOY[i] = info->pRegions[i].imageOffset.y; iOZ[i] = info->pRegions[i].imageOffset.z;
        iEW[i] = info->pRegions[i].imageExtent.width; iEH[i] = info->pRegions[i].imageExtent.height; iED[i] = info->pRegions[i].imageExtent.depth;
    }
    // Look up destination image format for correct bpp calculation
    uint32_t dstBpp = 4, dstBlockSize = 0;
    {
        ENC_LOCK; // CreateImage/DestroyImage may rehash or erase on another DXVK thread.
        auto fit = g_icd.imageFormats.find((uint64_t)info->dstImage);
        if (fit != g_icd.imageFormats.end()) {
            dstBpp = formatBpp(fit->second);
            dstBlockSize = formatBlockSize(fit->second);
        }
    }
    auto pixelData = gatherCopySourceData((uint64_t)info->srcBuffer, info->regionCount,
        bOff.data(), iEW.data(), iEH.data(), iED.data(), bRL.data(), bIH.data(), dstBpp, dstBlockSize);
    if (!pixelData.empty()) {
        g_icd.encoder.cmdCopyBufferToImageInline(toId(cb), (uint64_t)info->dstImage,
            info->dstImageLayout, info->regionCount,
            bOff.data(), bRL.data(), bIH.data(), iAsp.data(), iMip.data(), iBL.data(), iLC.data(),
            iOX.data(), iOY.data(), iOZ.data(), iEW.data(), iEH.data(), iED.data(),
            (uint32_t)pixelData.size(), pixelData.data());
    } else {
        // Fallback: use original path with separate WriteMemory.
        uint32_t fbBpp = (dstBpp != 0) ? dstBpp : 4u;
        for (uint32_t i = 0; i < info->regionCount; i++) {
            uint32_t rowPitch = (bRL[i] != 0 ? bRL[i] : iEW[i]) * fbBpp;
            uint32_t imgH     = (bIH[i] != 0 ? bIH[i] : iEH[i]);
            VkDeviceSize size = (VkDeviceSize)rowPitch * imgH * iED[i];
            g_icd.flushBufferRange((uint64_t)info->srcBuffer, info->pRegions[i].bufferOffset, size);
        }
        // Restore original offsets for non-inline path
        for (uint32_t i = 0; i < info->regionCount; i++)
            bOff[i] = (uint32_t)info->pRegions[i].bufferOffset;
        g_icd.encoder.cmdCopyBufferToImage(toId(cb), (uint64_t)info->srcBuffer, (uint64_t)info->dstImage,
            info->dstImageLayout, info->regionCount,
            bOff.data(), bRL.data(), bIH.data(), iAsp.data(), iMip.data(), iBL.data(), iLC.data(),
            iOX.data(), iOY.data(), iOZ.data(), iEW.data(), iEH.data(), iED.data());
    }
}
static void VKAPI_CALL icd_vkCmdCopyImage(VkCommandBuffer cb, VkImage srcImg, VkImageLayout srcLayout,
    VkImage dstImg, VkImageLayout dstLayout, uint32_t regionCount, const VkImageCopy* pRegions)
{
    static int ci1Log = 0;
    if (ci1Log++ < 20)
        icdDbg(("[ICD] CopyImage1: src=" + std::to_string((uint64_t)srcImg)
                + " dst=" + std::to_string((uint64_t)dstImg)
                + " regions=" + std::to_string(regionCount)).c_str());
    ENC_LOCK;
    auto off = g_icd.encoder.w_.beginCommand(VN_CMD_vkCmdCopyImage);
    g_icd.encoder.w_.writeU64(toId(cb));
    g_icd.encoder.w_.writeU64((uint64_t)srcImg);
    g_icd.encoder.w_.writeU32((uint32_t)srcLayout);
    g_icd.encoder.w_.writeU64((uint64_t)dstImg);
    g_icd.encoder.w_.writeU32((uint32_t)dstLayout);
    g_icd.encoder.w_.writeU32(regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        g_icd.encoder.w_.writeU32(pRegions[i].srcSubresource.aspectMask);
        g_icd.encoder.w_.writeU32(pRegions[i].srcSubresource.mipLevel);
        g_icd.encoder.w_.writeU32(pRegions[i].srcSubresource.baseArrayLayer);
        g_icd.encoder.w_.writeU32(pRegions[i].srcSubresource.layerCount);
        g_icd.encoder.w_.writeI32(pRegions[i].srcOffset.x);
        g_icd.encoder.w_.writeI32(pRegions[i].srcOffset.y);
        g_icd.encoder.w_.writeI32(pRegions[i].srcOffset.z);
        g_icd.encoder.w_.writeU32(pRegions[i].dstSubresource.aspectMask);
        g_icd.encoder.w_.writeU32(pRegions[i].dstSubresource.mipLevel);
        g_icd.encoder.w_.writeU32(pRegions[i].dstSubresource.baseArrayLayer);
        g_icd.encoder.w_.writeU32(pRegions[i].dstSubresource.layerCount);
        g_icd.encoder.w_.writeI32(pRegions[i].dstOffset.x);
        g_icd.encoder.w_.writeI32(pRegions[i].dstOffset.y);
        g_icd.encoder.w_.writeI32(pRegions[i].dstOffset.z);
        g_icd.encoder.w_.writeU32(pRegions[i].extent.width);
        g_icd.encoder.w_.writeU32(pRegions[i].extent.height);
        g_icd.encoder.w_.writeU32(pRegions[i].extent.depth);
    }
    g_icd.encoder.w_.endCommand(off);
}
static void VKAPI_CALL icd_vkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer buf, VkImage img, VkImageLayout layout,
    uint32_t regionCount, const VkBufferImageCopy* pRegions) {
    std::vector<uint32_t> bOff(regionCount), bRL(regionCount), bIH(regionCount);
    std::vector<uint32_t> iAsp(regionCount), iMip(regionCount), iBL(regionCount), iLC(regionCount);
    std::vector<int32_t> iOX(regionCount), iOY(regionCount), iOZ(regionCount);
    std::vector<uint32_t> iEW(regionCount), iEH(regionCount), iED(regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        bOff[i] = (uint32_t)pRegions[i].bufferOffset; bRL[i] = pRegions[i].bufferRowLength; bIH[i] = pRegions[i].bufferImageHeight;
        iAsp[i] = pRegions[i].imageSubresource.aspectMask; iMip[i] = pRegions[i].imageSubresource.mipLevel;
        iBL[i] = pRegions[i].imageSubresource.baseArrayLayer; iLC[i] = pRegions[i].imageSubresource.layerCount;
        iOX[i] = pRegions[i].imageOffset.x; iOY[i] = pRegions[i].imageOffset.y; iOZ[i] = pRegions[i].imageOffset.z;
        iEW[i] = pRegions[i].imageExtent.width; iEH[i] = pRegions[i].imageExtent.height; iED[i] = pRegions[i].imageExtent.depth;
    }
    uint32_t dstBpp = 4, dstBlockSize = 0;
    {
        ENC_LOCK; // CreateImage/DestroyImage may rehash or erase on another DXVK thread.
        auto fit = g_icd.imageFormats.find((uint64_t)img);
        if (fit != g_icd.imageFormats.end()) {
            dstBpp = formatBpp(fit->second);
            dstBlockSize = formatBlockSize(fit->second);
        }
    }
    auto pixelData = gatherCopySourceData((uint64_t)buf, regionCount,
        bOff.data(), iEW.data(), iEH.data(), iED.data(), bRL.data(), bIH.data(), dstBpp, dstBlockSize);
    if (!pixelData.empty()) {
        g_icd.encoder.cmdCopyBufferToImageInline(toId(cb), (uint64_t)img, layout, regionCount,
            bOff.data(), bRL.data(), bIH.data(), iAsp.data(), iMip.data(), iBL.data(), iLC.data(),
            iOX.data(), iOY.data(), iOZ.data(), iEW.data(), iEH.data(), iED.data(),
            (uint32_t)pixelData.size(), pixelData.data());
    } else {
        // V1 CBI FALLBACK — gatherCopySourceData returned empty
        {
            auto fmtIt = g_icd.imageFormats.find((uint64_t)img);
            VkFormat fmt = (fmtIt != g_icd.imageFormats.end()) ? fmtIt->second : VK_FORMAT_UNDEFINED;
            static int v1fb = 0;
            if (v1fb++ < 10)
                icdDbg(("[ICD] CBI-v1 FALLBACK #" + std::to_string(v1fb)
                        + " img=" + std::to_string((uint64_t)img)
                        + " fmt=" + std::to_string((int)fmt)
                        + " bpp=" + std::to_string(dstBpp)
                        + " blk=" + std::to_string(dstBlockSize)
                        + " buf=" + std::to_string((uint64_t)buf)
                        + " " + std::to_string(iEW[0]) + "x" + std::to_string(iEH[0])).c_str());
        }
        uint32_t fbBpp = (dstBpp != 0) ? dstBpp : 4u;
        for (uint32_t i = 0; i < regionCount; i++) {
            uint32_t rowPitch = (bRL[i] != 0 ? bRL[i] : iEW[i]) * fbBpp;
            uint32_t imgH     = (bIH[i] != 0 ? bIH[i] : iEH[i]);
            VkDeviceSize size = (VkDeviceSize)rowPitch * imgH * iED[i];
            g_icd.flushBufferRange((uint64_t)buf, pRegions[i].bufferOffset, size);
        }
        for (uint32_t i = 0; i < regionCount; i++)
            bOff[i] = (uint32_t)pRegions[i].bufferOffset;
        g_icd.encoder.cmdCopyBufferToImage(toId(cb), (uint64_t)buf, (uint64_t)img, layout, regionCount,
            bOff.data(), bRL.data(), bIH.data(), iAsp.data(), iMip.data(), iBL.data(), iLC.data(),
            iOX.data(), iOY.data(), iOZ.data(), iEW.data(), iEH.data(), iED.data());
    }
}
template<class Region>
static void copyDownloads(VkCommandBuffer cb, VkImage src, VkImageLayout layout,
                          VkBuffer dst, uint32_t count, const Region* regions) {
    ENC_LOCK;
    auto& w=g_icd.encoder.w_;
    for (uint32_t i=0;i<count;i++) {
        const auto& r=regions[i];
        auto sub=r.imageSubresource;
        if (r.imageExtent.depth!=1 || r.imageOffset.z || sub.layerCount!=1 ||
            (sub.aspectMask!=VK_IMAGE_ASPECT_COLOR_BIT &&
             !(g_icd.videoEnabled && (sub.aspectMask==VK_IMAGE_ASPECT_PLANE_0_BIT || sub.aspectMask==VK_IMAGE_ASPECT_PLANE_1_BIT)))) {
            g_icd.triggerDeviceLost("unsupported staging download subresource");
            return;
        }
        // Cloud playback also reads a full resolution BGRA staging image.
        // Keep the existing 12 MiB color-command bound. A UHD BGRA frame
        // fits the video reply (32 MiB) even at the LZ4 expansion bound.
        const uint32_t width = r.imageExtent.width, height = r.imageExtent.height;
        uint32_t rows = height;
        const auto fmt = g_icd.imageFormats.find((uint64_t)src);
        const uint32_t pitch = r.bufferRowLength ? r.bufferRowLength : width;
        if (g_icd.videoEnabled && sub.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT &&
            fmt != g_icd.imageFormats.end() && fmt->second >= VK_FORMAT_R8G8B8A8_UNORM &&
            fmt->second <= VK_FORMAT_B8G8R8A8_SRGB && width && width <= 16384 &&
            height && uint64_t(width)*height <= 3840ull*2160 && height <= 16384 &&
            pitch >= width && pitch <= 65536 && r.imageOffset.y >= 0 && r.imageOffset.y <= 16384 &&
            r.bufferOffset <= UINT64_MAX - uint64_t(pitch)*4*height) {
            rows = (12u << 20) / (width * 4);
            if (rows < height) {
                static std::atomic<unsigned> traces{0};
                if (traces.fetch_add(1) < 3)
                    icdDbg(("[ICD] Tiled BGRA download " + std::to_string(width) + "x" +
                            std::to_string(height) + " rows=" + std::to_string(rows)).c_str());
            }
        }
        uint32_t y = 0;
        do {
            const uint32_t n = std::min(rows, height-y);
            auto off=w.beginCommand(VN_CMD_BRIDGE_CopyImageToBuffer);
            w.writeU64(toId(cb)); w.writeU64((uint64_t)src); w.writeU64((uint64_t)dst);
            w.writeU32(layout); w.writeU64(r.bufferOffset + uint64_t(y)*pitch*4); w.writeU32(r.bufferRowLength);
            w.writeU32(sub.mipLevel); w.writeU32(sub.baseArrayLayer);
            w.writeI32(r.imageOffset.x); w.writeI32(r.imageOffset.y + int32_t(y));
            w.writeU32(width); w.writeU32(n);
            if(sub.aspectMask!=VK_IMAGE_ASPECT_COLOR_BIT) w.writeU32(sub.aspectMask);
            w.endCommand(off);
            y += n;
        } while (y < height);
        g_icd.downloadCBs_.insert(toId(cb));
    }
}
static void VKAPI_CALL icd_vkCmdCopyImageToBuffer2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2* v) {
    copyDownloads(cb,v->srcImage,v->srcImageLayout,v->dstBuffer,v->regionCount,v->pRegions);
}
// vkCmdCopyImage2 / vkCmdCopyImage2KHR (Vulkan 1.3)
static void VKAPI_CALL icd_vkCmdCopyImage2(VkCommandBuffer cb, const VkCopyImageInfo2* pInfo) {
    static int ci2Log = 0;
    if (ci2Log++ < 20)
        icdDbg(("[ICD] CopyImage2: src=" + std::to_string((uint64_t)pInfo->srcImage)
                + " dst=" + std::to_string((uint64_t)pInfo->dstImage)
                + " regions=" + std::to_string(pInfo->regionCount)).c_str());
    // Convert VkCopyImageInfo2 → encode as CmdCopyImage
    ENC_LOCK;
    auto off = g_icd.encoder.w_.beginCommand(VN_CMD_vkCmdCopyImage);
    g_icd.encoder.w_.writeU64(toId(cb));
    g_icd.encoder.w_.writeU64((uint64_t)pInfo->srcImage);
    g_icd.encoder.w_.writeU32((uint32_t)pInfo->srcImageLayout);
    g_icd.encoder.w_.writeU64((uint64_t)pInfo->dstImage);
    g_icd.encoder.w_.writeU32((uint32_t)pInfo->dstImageLayout);
    g_icd.encoder.w_.writeU32(pInfo->regionCount);
    for (uint32_t i = 0; i < pInfo->regionCount; i++) {
        const auto& r = pInfo->pRegions[i];
        g_icd.encoder.w_.writeU32(r.srcSubresource.aspectMask);
        g_icd.encoder.w_.writeU32(r.srcSubresource.mipLevel);
        g_icd.encoder.w_.writeU32(r.srcSubresource.baseArrayLayer);
        g_icd.encoder.w_.writeU32(r.srcSubresource.layerCount);
        g_icd.encoder.w_.writeI32(r.srcOffset.x);
        g_icd.encoder.w_.writeI32(r.srcOffset.y);
        g_icd.encoder.w_.writeI32(r.srcOffset.z);
        g_icd.encoder.w_.writeU32(r.dstSubresource.aspectMask);
        g_icd.encoder.w_.writeU32(r.dstSubresource.mipLevel);
        g_icd.encoder.w_.writeU32(r.dstSubresource.baseArrayLayer);
        g_icd.encoder.w_.writeU32(r.dstSubresource.layerCount);
        g_icd.encoder.w_.writeI32(r.dstOffset.x);
        g_icd.encoder.w_.writeI32(r.dstOffset.y);
        g_icd.encoder.w_.writeI32(r.dstOffset.z);
        g_icd.encoder.w_.writeU32(r.extent.width);
        g_icd.encoder.w_.writeU32(r.extent.height);
        g_icd.encoder.w_.writeU32(r.extent.depth);
    }
    g_icd.encoder.w_.endCommand(off);
}

// vkCmdBlitImage (core 1.0)
static void VKAPI_CALL icd_vkCmdBlitImage(VkCommandBuffer cb, VkImage srcImg, VkImageLayout srcLayout,
    VkImage dstImg, VkImageLayout dstLayout, uint32_t regionCount, const VkImageBlit* pRegions, VkFilter filter)
{
    ENC_LOCK;
    auto off = g_icd.encoder.w_.beginCommand(VN_CMD_vkCmdBlitImage);
    g_icd.encoder.w_.writeU64(toId(cb));
    g_icd.encoder.w_.writeU64((uint64_t)srcImg);
    g_icd.encoder.w_.writeU32((uint32_t)srcLayout);
    g_icd.encoder.w_.writeU64((uint64_t)dstImg);
    g_icd.encoder.w_.writeU32((uint32_t)dstLayout);
    g_icd.encoder.w_.writeU32(regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        const auto& r = pRegions[i];
        g_icd.encoder.w_.writeU32(r.srcSubresource.aspectMask);
        g_icd.encoder.w_.writeU32(r.srcSubresource.mipLevel);
        g_icd.encoder.w_.writeU32(r.srcSubresource.baseArrayLayer);
        g_icd.encoder.w_.writeU32(r.srcSubresource.layerCount);
        for (int j = 0; j < 2; j++) {
            g_icd.encoder.w_.writeI32(r.srcOffsets[j].x);
            g_icd.encoder.w_.writeI32(r.srcOffsets[j].y);
            g_icd.encoder.w_.writeI32(r.srcOffsets[j].z);
        }
        g_icd.encoder.w_.writeU32(r.dstSubresource.aspectMask);
        g_icd.encoder.w_.writeU32(r.dstSubresource.mipLevel);
        g_icd.encoder.w_.writeU32(r.dstSubresource.baseArrayLayer);
        g_icd.encoder.w_.writeU32(r.dstSubresource.layerCount);
        for (int j = 0; j < 2; j++) {
            g_icd.encoder.w_.writeI32(r.dstOffsets[j].x);
            g_icd.encoder.w_.writeI32(r.dstOffsets[j].y);
            g_icd.encoder.w_.writeI32(r.dstOffsets[j].z);
        }
    }
    g_icd.encoder.w_.writeU32((uint32_t)filter);
    g_icd.encoder.w_.endCommand(off);
}

// vkCmdBlitImage2 / vkCmdBlitImage2KHR (Vulkan 1.3)
static void VKAPI_CALL icd_vkCmdBlitImage2(VkCommandBuffer cb, const VkBlitImageInfo2* pInfo) {
    ENC_LOCK;
    auto off = g_icd.encoder.w_.beginCommand(VN_CMD_vkCmdBlitImage);
    g_icd.encoder.w_.writeU64(toId(cb));
    g_icd.encoder.w_.writeU64((uint64_t)pInfo->srcImage);
    g_icd.encoder.w_.writeU32((uint32_t)pInfo->srcImageLayout);
    g_icd.encoder.w_.writeU64((uint64_t)pInfo->dstImage);
    g_icd.encoder.w_.writeU32((uint32_t)pInfo->dstImageLayout);
    g_icd.encoder.w_.writeU32(pInfo->regionCount);
    for (uint32_t i = 0; i < pInfo->regionCount; i++) {
        const auto& r = pInfo->pRegions[i];
        g_icd.encoder.w_.writeU32(r.srcSubresource.aspectMask);
        g_icd.encoder.w_.writeU32(r.srcSubresource.mipLevel);
        g_icd.encoder.w_.writeU32(r.srcSubresource.baseArrayLayer);
        g_icd.encoder.w_.writeU32(r.srcSubresource.layerCount);
        for (int j = 0; j < 2; j++) {
            g_icd.encoder.w_.writeI32(r.srcOffsets[j].x);
            g_icd.encoder.w_.writeI32(r.srcOffsets[j].y);
            g_icd.encoder.w_.writeI32(r.srcOffsets[j].z);
        }
        g_icd.encoder.w_.writeU32(r.dstSubresource.aspectMask);
        g_icd.encoder.w_.writeU32(r.dstSubresource.mipLevel);
        g_icd.encoder.w_.writeU32(r.dstSubresource.baseArrayLayer);
        g_icd.encoder.w_.writeU32(r.dstSubresource.layerCount);
        for (int j = 0; j < 2; j++) {
            g_icd.encoder.w_.writeI32(r.dstOffsets[j].x);
            g_icd.encoder.w_.writeI32(r.dstOffsets[j].y);
            g_icd.encoder.w_.writeI32(r.dstOffsets[j].z);
        }
    }
    g_icd.encoder.w_.writeU32((uint32_t)pInfo->filter);
    g_icd.encoder.w_.endCommand(off);
}

static void VKAPI_CALL icd_vkCmdCopyImageToBuffer(VkCommandBuffer cb, VkImage src, VkImageLayout layout, VkBuffer dst, uint32_t count, const VkBufferImageCopy* r) {
    copyDownloads(cb,src,layout,dst,count,r);
}
// The legacy wire uses 32-bit flags. Conservatively widen sync2-only bits
// instead of losing COPY, shader sampled/storage reads and storage writes.
static uint32_t legacyStages(uint64_t stages) {
    return uint32_t(stages) | ((stages >> 32) ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : 0u);
}
static uint32_t legacyAccess(uint64_t access) {
    uint32_t flags = uint32_t(access);
    if (access & (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT))
        flags |= VK_ACCESS_SHADER_READ_BIT;
    if (access & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)
        flags |= VK_ACCESS_SHADER_WRITE_BIT;
    if (access >> 35) flags |= VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    return flags;
}

static void VKAPI_CALL icd_vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
    VkDependencyFlags flags, uint32_t memoryCount, const VkMemoryBarrier* memory,
    uint32_t bufferCount, const VkBufferMemoryBarrier* buffers,
    uint32_t imageBarrierCount, const VkImageMemoryBarrier* pImageBarriers) {
    // Single queue bridge. Conservatively widen buffer ranges to a global barrier.
    uint32_t src = 0, dst = 0;
    for (uint32_t i = 0; i < memoryCount; ++i) {
        src |= memory[i].srcAccessMask;
        dst |= memory[i].dstAccessMask;
    }
    for (uint32_t i = 0; i < bufferCount; ++i) {
        src |= buffers[i].srcAccessMask;
        dst |= buffers[i].dstAccessMask;
    }
    ENC_LOCK;
    std::vector<uint64_t> images(imageBarrierCount);
    std::vector<uint32_t> oldLayouts(imageBarrierCount), newLayouts(imageBarrierCount);
    std::vector<uint32_t> srcAccess(imageBarrierCount), dstAccess(imageBarrierCount);
    std::vector<uint32_t> baseMips(imageBarrierCount), levelCounts(imageBarrierCount);
    for (uint32_t i = 0; i < imageBarrierCount; i++) {
        images[i] = (uint64_t)pImageBarriers[i].image;
        oldLayouts[i] = pImageBarriers[i].oldLayout;
        newLayouts[i] = pImageBarriers[i].newLayout;
        srcAccess[i] = pImageBarriers[i].srcAccessMask;
        dstAccess[i] = pImageBarriers[i].dstAccessMask;
        baseMips[i] = pImageBarriers[i].subresourceRange.baseMipLevel;
        levelCounts[i] = pImageBarriers[i].subresourceRange.levelCount;
    }
    g_icd.encoder.cmdPipelineBarrier(toId(cb), srcStage, dstStage,
        imageBarrierCount, images.data(), oldLayouts.data(), newLayouts.data(),
        srcAccess.data(), dstAccess.data(), baseMips.data(), levelCounts.data(),
        memoryCount || bufferCount || !imageBarrierCount, src, dst, flags);
}
static void VKAPI_CALL icd_vkCmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo* pInfo) {
    if (!pInfo) return;
    // DXVK folds same-layout transfers (including glyph atlas updates)
    // into memory barriers, often without any image barrier in the batch.
    const bool hasMemory = pInfo->memoryBarrierCount || pInfo->bufferMemoryBarrierCount;
    if (!hasMemory && !pInfo->imageMemoryBarrierCount) return;
    std::vector<uint64_t> images(pInfo->imageMemoryBarrierCount);
    std::vector<uint32_t> oldLayouts(pInfo->imageMemoryBarrierCount), newLayouts(pInfo->imageMemoryBarrierCount);
    std::vector<uint32_t> srcAccess(pInfo->imageMemoryBarrierCount), dstAccess(pInfo->imageMemoryBarrierCount);
    std::vector<uint32_t> baseMips(pInfo->imageMemoryBarrierCount), levelCounts(pInfo->imageMemoryBarrierCount);
    uint32_t srcStage = 0, dstStage = 0, src = 0, dst = 0;
    auto merge = [&](const auto& b) {
        srcStage |= legacyStages(b.srcStageMask);
        dstStage |= legacyStages(b.dstStageMask);
        src |= legacyAccess(b.srcAccessMask);
        dst |= legacyAccess(b.dstAccessMask);
    };
    for (uint32_t i = 0; i < pInfo->memoryBarrierCount; ++i)
        merge(pInfo->pMemoryBarriers[i]);
    for (uint32_t i = 0; i < pInfo->bufferMemoryBarrierCount; ++i)
        merge(pInfo->pBufferMemoryBarriers[i]);
    for (uint32_t i = 0; i < pInfo->imageMemoryBarrierCount; i++) {
        const auto& b = pInfo->pImageMemoryBarriers[i];
        images[i] = (uint64_t)b.image;
        oldLayouts[i] = b.oldLayout;
        newLayouts[i] = b.newLayout;
        srcAccess[i] = legacyAccess(b.srcAccessMask);
        dstAccess[i] = legacyAccess(b.dstAccessMask);
        baseMips[i] = b.subresourceRange.baseMipLevel;
        levelCounts[i] = b.subresourceRange.levelCount;
        srcStage |= legacyStages(b.srcStageMask);
        dstStage |= legacyStages(b.dstStageMask);
    }
    g_icd.encoder.cmdPipelineBarrier(toId(cb), srcStage, dstStage,
        pInfo->imageMemoryBarrierCount, images.data(), oldLayouts.data(), newLayouts.data(),
        srcAccess.data(), dstAccess.data(), baseMips.data(), levelCounts.data(),
        hasMemory, src, dst, pInfo->dependencyFlags);
}
static void VKAPI_CALL icd_vkCmdClearColorImage(VkCommandBuffer cb, VkImage image, VkImageLayout layout,
        const VkClearColorValue* color, uint32_t count, const VkImageSubresourceRange* ranges) {
    VkClearValue value{};
    value.color = *color;
    g_icd.encoder.cmdClearImage(toId(cb), (uint64_t)image, layout, value, false, count, ranges);
}
static void VKAPI_CALL icd_vkCmdClearDepthStencilImage(VkCommandBuffer cb, VkImage image, VkImageLayout layout,
        const VkClearDepthStencilValue* clear, uint32_t count, const VkImageSubresourceRange* ranges) {
    VkClearValue value{};
    value.depthStencil = *clear;
    g_icd.encoder.cmdClearImage(toId(cb), (uint64_t)image, layout, value, true, count, ranges);
}
static void VKAPI_CALL icd_vkCmdClearAttachments(VkCommandBuffer cb, uint32_t attachmentCount, const VkClearAttachment* pAttachments, uint32_t rectCount, const VkClearRect* pRects) {
    g_icd.encoder.cmdClearAttachments(toId(cb), attachmentCount, pAttachments, rectCount, pRects);
}
static void VKAPI_CALL icd_vkCmdSetStencilReference(VkCommandBuffer cb, VkStencilFaceFlags faceMask, uint32_t reference) {
    g_icd.encoder.cmdSetStencilReference(toId(cb), (uint32_t)faceMask, reference);
}
static void VKAPI_CALL icd_vkCmdSetBlendConstants(VkCommandBuffer cb, const float blendConstants[4]) {
    g_icd.encoder.cmdSetBlendConstants(toId(cb),
        blendConstants[0], blendConstants[1], blendConstants[2], blendConstants[3]);
}
static void VKAPI_CALL icd_vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout layout,
    VkShaderStageFlags stageFlags, uint32_t offset, uint32_t size, const void* pValues) {
    g_icd.encoder.cmdPushConstants(toId(cb), (uint64_t)layout, stageFlags, offset, size, pValues);
}
static void VKAPI_CALL icd_vkCmdDispatch(VkCommandBuffer cb, uint32_t gx, uint32_t gy, uint32_t gz) {
    g_icd.encoder.cmdDispatch(toId(cb), gx, gy, gz);
}
static void VKAPI_CALL icd_vkCmdDispatchIndirect(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset) {
    g_icd.encoder.cmdDispatchIndirect(toId(cb), (uint64_t)buffer, offset);
}
static void VKAPI_CALL icd_vkCmdFillBuffer(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkDeviceSize sz, uint32_t data) {
    g_icd.encoder.cmdFillBuffer(toId(cb), (uint64_t)buf, off, sz, data);
}
static void VKAPI_CALL icd_vkCmdUpdateBuffer(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize offset, VkDeviceSize dataSize, const void* pData) {
    g_icd.encoder.cmdUpdateBuffer(toId(cb), (uint64_t)buf, offset, dataSize, pData);
}
static void VKAPI_CALL icd_vkCmdResolveImage(VkCommandBuffer cb, VkImage srcImg, VkImageLayout srcLayout,
    VkImage dstImg, VkImageLayout dstLayout, uint32_t regionCount, const VkImageResolve* pRegions)
{
    static int riLog = 0;
    if (riLog++ < 20)
        icdDbg(("[ICD] ResolveImage: src=" + std::to_string((uint64_t)srcImg)
                + " dst=" + std::to_string((uint64_t)dstImg)
                + " regions=" + std::to_string(regionCount)).c_str());
    ENC_LOCK;
    auto off = g_icd.encoder.w_.beginCommand(VN_CMD_vkCmdResolveImage);
    g_icd.encoder.w_.writeU64(toId(cb));
    g_icd.encoder.w_.writeU64((uint64_t)srcImg);
    g_icd.encoder.w_.writeU32((uint32_t)srcLayout);
    g_icd.encoder.w_.writeU64((uint64_t)dstImg);
    g_icd.encoder.w_.writeU32((uint32_t)dstLayout);
    g_icd.encoder.w_.writeU32(regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        g_icd.encoder.w_.writeU32(pRegions[i].srcSubresource.aspectMask);
        g_icd.encoder.w_.writeU32(pRegions[i].srcSubresource.mipLevel);
        g_icd.encoder.w_.writeU32(pRegions[i].srcSubresource.baseArrayLayer);
        g_icd.encoder.w_.writeU32(pRegions[i].srcSubresource.layerCount);
        g_icd.encoder.w_.writeI32(pRegions[i].srcOffset.x);
        g_icd.encoder.w_.writeI32(pRegions[i].srcOffset.y);
        g_icd.encoder.w_.writeI32(pRegions[i].srcOffset.z);
        g_icd.encoder.w_.writeU32(pRegions[i].dstSubresource.aspectMask);
        g_icd.encoder.w_.writeU32(pRegions[i].dstSubresource.mipLevel);
        g_icd.encoder.w_.writeU32(pRegions[i].dstSubresource.baseArrayLayer);
        g_icd.encoder.w_.writeU32(pRegions[i].dstSubresource.layerCount);
        g_icd.encoder.w_.writeI32(pRegions[i].dstOffset.x);
        g_icd.encoder.w_.writeI32(pRegions[i].dstOffset.y);
        g_icd.encoder.w_.writeI32(pRegions[i].dstOffset.z);
        g_icd.encoder.w_.writeU32(pRegions[i].extent.width);
        g_icd.encoder.w_.writeU32(pRegions[i].extent.height);
        g_icd.encoder.w_.writeU32(pRegions[i].extent.depth);
    }
    g_icd.encoder.w_.endCommand(off);
}
static void VKAPI_CALL icd_vkCmdSetEvent(VkCommandBuffer, VkEvent, VkPipelineStageFlags) {}
static void VKAPI_CALL icd_vkCmdResetEvent(VkCommandBuffer, VkEvent, VkPipelineStageFlags) {}
static void VKAPI_CALL icd_vkCmdSetEvent2(VkCommandBuffer, VkEvent, const VkDependencyInfo*) {}
static void VKAPI_CALL icd_vkCmdResetEvent2(VkCommandBuffer, VkEvent, VkPipelineStageFlags2) {}
static void VKAPI_CALL icd_vkCmdWaitEvents(VkCommandBuffer, uint32_t, const VkEvent*, VkPipelineStageFlags, VkPipelineStageFlags, uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*) {}
static void VKAPI_CALL icd_vkCmdWaitEvents2(VkCommandBuffer, uint32_t, const VkEvent*, const VkDependencyInfo*) {}
static void VKAPI_CALL icd_vkCmdWriteTimestamp(VkCommandBuffer, VkPipelineStageFlagBits, VkQueryPool, uint32_t) {}
static void VKAPI_CALL icd_vkCmdWriteTimestamp2(VkCommandBuffer, VkPipelineStageFlags2, VkQueryPool, uint32_t) {}
static void VKAPI_CALL icd_vkCmdBeginQuery(VkCommandBuffer, VkQueryPool, uint32_t, VkQueryControlFlags) {}
static void VKAPI_CALL icd_vkCmdEndQuery(VkCommandBuffer, VkQueryPool, uint32_t) {}
static void VKAPI_CALL icd_vkCmdResetQueryPool(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t) {}
static void VKAPI_CALL icd_vkCmdCopyQueryPoolResults(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t, VkBuffer, VkDeviceSize, VkDeviceSize, VkQueryResultFlags) {}

// --- Event / Query / misc ---

static VkResult VKAPI_CALL icd_vkCreateEvent(VkDevice, const VkEventCreateInfo*, const VkAllocationCallbacks*, VkEvent* p) {
    *p = (VkEvent)g_icd.handles.alloc(); return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkDestroyEvent(VkDevice, VkEvent, const VkAllocationCallbacks*) {}
static VkResult VKAPI_CALL icd_vkSetEvent(VkDevice, VkEvent) { return VK_SUCCESS; }
static VkResult VKAPI_CALL icd_vkResetEvent(VkDevice, VkEvent) { return VK_SUCCESS; }
static VkResult VKAPI_CALL icd_vkGetEventStatus(VkDevice, VkEvent) { return VK_EVENT_SET; }
static VkResult VKAPI_CALL icd_vkGetEventStatusKHR(VkDevice, VkEvent) { return VK_EVENT_SET; }
static VkResult VKAPI_CALL icd_vkCreateQueryPool(VkDevice, const VkQueryPoolCreateInfo*, const VkAllocationCallbacks*, VkQueryPool* p) {
    *p = (VkQueryPool)g_icd.handles.alloc(); return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkDestroyQueryPool(VkDevice, VkQueryPool, const VkAllocationCallbacks*) {}
static VkResult VKAPI_CALL icd_vkGetQueryPoolResults(VkDevice, VkQueryPool, uint32_t, uint32_t, size_t, void*, VkDeviceSize, VkQueryResultFlags) {
    return VK_NOT_READY;
}
static void VKAPI_CALL icd_vkResetQueryPool(VkDevice, VkQueryPool, uint32_t, uint32_t) {}

static VkResult VKAPI_CALL icd_vkCreateComputePipelines(VkDevice, VkPipelineCache, uint32_t count, const VkComputePipelineCreateInfo* pInfos,
    const VkAllocationCallbacks*, VkPipeline* p) {
    for (uint32_t i = 0; i < count; i++) {
        uint64_t id = g_icd.handles.alloc();
        p[i] = (VkPipeline)id;
        g_icd.encoder.cmdCreateComputePipeline(1, id,
            (uint64_t)pInfos[i].layout, (uint64_t)pInfos[i].stage.module);
    }
    return VK_SUCCESS;
}

static void VKAPI_CALL icd_vkGetPhysicalDeviceSparseImageFormatProperties(VkPhysicalDevice, VkFormat, VkImageType,
    VkSampleCountFlagBits, VkImageUsageFlags, VkImageTiling, uint32_t* pCount, VkSparseImageFormatProperties*) { *pCount = 0; }

static VkResult VKAPI_CALL icd_vkGetPhysicalDeviceImageFormatProperties(VkPhysicalDevice, VkFormat fmt, VkImageType,
    VkImageTiling tiling, VkImageUsageFlags, VkImageCreateFlags, VkImageFormatProperties* p) {
    if (fmt >= VK_FORMAT_D16_UNORM && fmt <= VK_FORMAT_D32_SFLOAT_S8_UINT) {
        const auto& f = g_icd.depthFormats[fmt - VK_FORMAT_D16_UNORM];
        if (!(tiling == VK_IMAGE_TILING_LINEAR ? f.linearTilingFeatures : f.optimalTilingFeatures)) {
            *p = {};
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
    }
    p->maxExtent = { 16384, 16384, 2048 };
    p->maxMipLevels = 15;
    p->maxArrayLayers = 2048;
    p->sampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    p->maxResourceSize = 2ull * 1024 * 1024 * 1024;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL icd_vkGetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice pd,
    const VkPhysicalDeviceImageFormatInfo2* pInfo, VkImageFormatProperties2* p) {
    for(auto ext=static_cast<const VkBaseInStructure*>(pInfo->pNext);ext;ext=ext->pNext){
        if(ext->sType==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO &&
           reinterpret_cast<const VkPhysicalDeviceExternalImageFormatInfo*>(ext)->handleType){
            p->imageFormatProperties={};
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
    }
    return icd_vkGetPhysicalDeviceImageFormatProperties(pd, pInfo->format, pInfo->type,
        pInfo->tiling, pInfo->usage, pInfo->flags, &p->imageFormatProperties);
}

static void VKAPI_CALL icd_vkFlushMappedMemoryRanges() {}
static void VKAPI_CALL icd_vkInvalidateMappedMemoryRanges() {}

// --- Additional stubs DXVK queries ---

static void VKAPI_CALL icd_vkGetPhysicalDeviceExternalSemaphoreProperties(VkPhysicalDevice, const VkPhysicalDeviceExternalSemaphoreInfo*, VkExternalSemaphoreProperties* p) {
    p->exportFromImportedHandleTypes=0;
    p->compatibleHandleTypes=0;
    p->externalSemaphoreFeatures=0;
}

static void VKAPI_CALL icd_vkGetPhysicalDeviceSparseImageFormatProperties2(VkPhysicalDevice, const VkPhysicalDeviceSparseImageFormatInfo2*, uint32_t* pCount, VkSparseImageFormatProperties2*) { *pCount = 0; }

static VkResult VKAPI_CALL icd_vkGetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice pd, const VkPhysicalDeviceSurfaceInfo2KHR* info, VkSurfaceCapabilities2KHR* p) {
    return icd_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, info ? info->surface : VK_NULL_HANDLE, &p->surfaceCapabilities);
}

static VkResult VKAPI_CALL icd_vkGetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR*, uint32_t* pCount, VkSurfaceFormat2KHR* p) {
    if (!p) { *pCount = (uint32_t)g_icd.surfaceFormats.size(); return VK_SUCCESS; }
    uint32_t n = (uint32_t)g_icd.surfaceFormats.size();
    if (*pCount < n) n = *pCount;
    for (uint32_t i = 0; i < n; i++) {
        p[i].sType = VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR;
        p[i].surfaceFormat = g_icd.surfaceFormats[i];
    }
    *pCount = n;
    return VK_SUCCESS;
}

static VkBool32 VKAPI_CALL icd_vkGetPhysicalDeviceWin32PresentationSupportKHR(VkPhysicalDevice, uint32_t) { return VK_TRUE; }

// Debug utils - no-ops
static void VKAPI_CALL icd_vkCmdBeginDebugUtilsLabelEXT(VkCommandBuffer, const VkDebugUtilsLabelEXT*) {}
static void VKAPI_CALL icd_vkCmdEndDebugUtilsLabelEXT(VkCommandBuffer) {}
static void VKAPI_CALL icd_vkCmdInsertDebugUtilsLabelEXT(VkCommandBuffer, const VkDebugUtilsLabelEXT*) {}
static VkResult VKAPI_CALL icd_vkCreateDebugUtilsMessengerEXT(VkInstance, const VkDebugUtilsMessengerCreateInfoEXT*, const VkAllocationCallbacks*, VkDebugUtilsMessengerEXT* p) {
    *p = (VkDebugUtilsMessengerEXT)g_icd.handles.alloc(); return VK_SUCCESS;
}
static void VKAPI_CALL icd_vkDestroyDebugUtilsMessengerEXT(VkInstance, VkDebugUtilsMessengerEXT, const VkAllocationCallbacks*) {}
static void VKAPI_CALL icd_vkSubmitDebugUtilsMessageEXT(VkInstance, VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT*) {}

static VkResult VKAPI_CALL icd_vkGetPhysicalDeviceSurfacePresentModes2EXT(VkPhysicalDevice pd, const VkPhysicalDeviceSurfaceInfo2KHR*, uint32_t* pCount, VkPresentModeKHR* p) {
    return icd_vkGetPhysicalDeviceSurfacePresentModesKHR(pd, VK_NULL_HANDLE, pCount, p);
}

static VkResult VKAPI_CALL icd_vkReleaseSwapchainImagesEXT(VkDevice, const void*) { return VK_SUCCESS; }

// --- GetDeviceProcAddr ---

static PFN_vkVoidFunction VKAPI_CALL icd_vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    return lookupFunc(pName);
}

// =============================================================
// Function dispatch table
// =============================================================

struct FuncEntry {
    const char* name;
    PFN_vkVoidFunction func;
};

#define ENTRY(fn) { #fn, reinterpret_cast<PFN_vkVoidFunction>(icd_##fn) }

// --- Proper mocks for display/debug query functions ---
// Return well-defined "not available" results instead of leaving output uninitialized.
static void VKAPI_CALL icd_vkDebugReportMessageEXT(VkInstance, VkDebugReportFlagsEXT, VkDebugReportObjectTypeEXT,
    uint64_t, size_t, int32_t, const char*, const char*) {}
static void VKAPI_CALL icd_vkDestroyDebugReportCallbackEXT(VkInstance, VkDebugReportCallbackEXT, const VkAllocationCallbacks*) {}
static VkResult VKAPI_CALL icd_vkCreateDebugReportCallbackEXT(VkInstance, const void*, const VkAllocationCallbacks*, VkDebugReportCallbackEXT* p) {
    *p = (VkDebugReportCallbackEXT)1; return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkGetDisplayPlaneSupportedDisplaysKHR(VkPhysicalDevice, uint32_t, uint32_t* pCount, VkDisplayKHR*) {
    *pCount = 0; return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkGetDisplayModePropertiesKHR(VkPhysicalDevice, VkDisplayKHR, uint32_t* pCount, void*) {
    *pCount = 0; return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkGetDisplayPlaneCapabilitiesKHR(VkPhysicalDevice, VkDisplayModeKHR, uint32_t, VkDisplayPlaneCapabilitiesKHR* p) {
    memset(p, 0, sizeof(*p)); return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkGetDisplayModeProperties2KHR(VkPhysicalDevice, VkDisplayKHR, uint32_t* pCount, void*) {
    *pCount = 0; return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkGetDisplayPlaneCapabilities2KHR(VkPhysicalDevice, const void*, VkDisplayPlaneCapabilities2KHR* p) {
    memset(p, 0, sizeof(*p)); p->sType = VK_STRUCTURE_TYPE_DISPLAY_PLANE_CAPABILITIES_2_KHR; return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkReleaseDisplayEXT(VkPhysicalDevice, VkDisplayKHR) { return VK_SUCCESS; }
static VkResult VKAPI_CALL icd_vkGetPhysicalDeviceSurfaceCapabilities2EXT(VkPhysicalDevice pd, VkSurfaceKHR surface, void* pCaps) {
    // Fill via the KHR path first (correct window size from GetClientRect)
    VkSurfaceCapabilitiesKHR khrCaps;
    icd_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surface, &khrCaps);
    memset(pCaps, 0, sizeof(VkSurfaceCapabilities2EXT));
    auto* c = static_cast<VkSurfaceCapabilities2EXT*>(pCaps);
    c->sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_EXT;
    c->minImageCount = khrCaps.minImageCount;
    c->maxImageCount = khrCaps.maxImageCount;
    c->currentExtent = khrCaps.currentExtent;
    c->minImageExtent = khrCaps.minImageExtent;
    c->maxImageExtent = khrCaps.maxImageExtent;
    c->maxImageArrayLayers = khrCaps.maxImageArrayLayers;
    c->supportedTransforms = khrCaps.supportedTransforms;
    c->currentTransform = khrCaps.currentTransform;
    c->supportedCompositeAlpha = khrCaps.supportedCompositeAlpha;
    c->supportedUsageFlags = khrCaps.supportedUsageFlags | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL icd_vkGetDrmDisplayEXT(VkPhysicalDevice, int32_t, uint32_t, VkDisplayKHR* p) {
    *p = VK_NULL_HANDLE; return VK_ERROR_INITIALIZATION_FAILED;
}
static VkResult VKAPI_CALL icd_vkGetWinrtDisplayNV(VkPhysicalDevice, uint32_t, VkDisplayKHR* p) {
    *p = VK_NULL_HANDLE; return VK_ERROR_INITIALIZATION_FAILED;
}
static void VKAPI_CALL icd_vkGetPhysicalDeviceQueueFamilyPerformanceQueryPassesKHR(
    VkPhysicalDevice, const void*, uint32_t* pNumPasses) { *pNumPasses = 0; }

static const FuncEntry g_funcTable[] = {
    // Instance
    ENTRY(vkCreateInstance),
    ENTRY(vkDestroyInstance),
    ENTRY(vkEnumeratePhysicalDevices),
    ENTRY(vkEnumerateInstanceExtensionProperties),
    ENTRY(vkEnumerateInstanceLayerProperties),
    ENTRY(vkEnumerateInstanceVersion),
    ENTRY(vkGetDeviceProcAddr),

    // Physical device
    ENTRY(vkGetPhysicalDeviceProperties),
    ENTRY(vkGetPhysicalDeviceProperties2),
    ENTRY(vkGetPhysicalDeviceFeatures),
    ENTRY(vkGetPhysicalDeviceFeatures2),
    ENTRY(vkGetPhysicalDeviceMemoryProperties),
    ENTRY(vkGetPhysicalDeviceMemoryProperties2),
    ENTRY(vkGetPhysicalDeviceQueueFamilyProperties),
    ENTRY(vkGetPhysicalDeviceQueueFamilyProperties2),
    ENTRY(vkEnumerateDeviceExtensionProperties),
    ENTRY(vkGetPhysicalDeviceFormatProperties),
    ENTRY(vkGetPhysicalDeviceFormatProperties2),
    ENTRY(vkGetPhysicalDeviceImageFormatProperties),
    ENTRY(vkGetPhysicalDeviceImageFormatProperties2),
    ENTRY(vkGetPhysicalDeviceSparseImageFormatProperties),

    // Surface
    ENTRY(vkCreateWin32SurfaceKHR),
    ENTRY(vkDestroySurfaceKHR),
    ENTRY(vkGetPhysicalDeviceSurfaceSupportKHR),
    ENTRY(vkGetPhysicalDeviceSurfaceCapabilitiesKHR),
    ENTRY(vkGetPhysicalDeviceSurfaceFormatsKHR),
    ENTRY(vkGetPhysicalDeviceSurfacePresentModesKHR),

    // Device
    ENTRY(vkCreateDevice),
    ENTRY(vkDestroyDevice),
    ENTRY(vkGetDeviceQueue),
    ENTRY(vkDeviceWaitIdle),
    ENTRY(vkQueueWaitIdle),
    ENTRY(vkGetDeviceQueue2),
    ENTRY(vkBindBufferMemory2),
    ENTRY(vkBindImageMemory2),
    ENTRY(vkGetBufferDeviceAddress),
    ENTRY(vkGetBufferOpaqueCaptureAddress),
    ENTRY(vkGetDeviceMemoryOpaqueCaptureAddress),
    ENTRY(vkGetSemaphoreCounterValue),
    ENTRY(vkWaitSemaphores),
    ENTRY(vkSignalSemaphore),

    // Swapchain
    ENTRY(vkCreateSwapchainKHR),
    ENTRY(vkDestroySwapchainKHR),
    ENTRY(vkGetSwapchainImagesKHR),
    ENTRY(vkAcquireNextImageKHR),
    ENTRY(vkQueuePresentKHR),

    // Memory
    ENTRY(vkAllocateMemory),
    ENTRY(vkFreeMemory),
    ENTRY(vkMapMemory),
    ENTRY(vkMapMemory2),
    {"vkMapMemory2KHR", (PFN_vkVoidFunction)icd_vkMapMemory2},
    ENTRY(vkUnmapMemory2),
    {"vkUnmapMemory2KHR", (PFN_vkVoidFunction)icd_vkUnmapMemory2},
    ENTRY(vkUnmapMemory),
    ENTRY(vkBindBufferMemory),
    ENTRY(vkBindImageMemory),
    ENTRY(vkGetBufferMemoryRequirements),
    ENTRY(vkGetImageMemoryRequirements),
    ENTRY(vkGetBufferMemoryRequirements2),
    ENTRY(vkGetImageMemoryRequirements2),
    ENTRY(vkGetDeviceBufferMemoryRequirements),
    ENTRY(vkGetDeviceImageMemoryRequirements),
    ENTRY(vkFlushMappedMemoryRanges),
    ENTRY(vkInvalidateMappedMemoryRanges),

    // Buffer / Image
    ENTRY(vkCreateBuffer),
    ENTRY(vkDestroyBuffer),
    ENTRY(vkCreateImage),
    ENTRY(vkDestroyImage),
    ENTRY(vkCreateImageView),
    {"vkGetImageViewHandleNVX", (PFN_vkVoidFunction)icd_vkGetImageViewHandleNVX},
    {"vkGetImageViewHandle64NVX", (PFN_vkVoidFunction)icd_vkGetImageViewHandleNVX},
    {"vkGetImageViewAddressNVX", (PFN_vkVoidFunction)icd_vkGetImageViewAddressNVX},
    ENTRY(vkDestroyImageView),

    // Shader / Pipeline
    ENTRY(vkCreateShaderModule),
    ENTRY(vkDestroyShaderModule),
    ENTRY(vkCreatePipelineLayout),
    ENTRY(vkDestroyPipelineLayout),
    ENTRY(vkCreateGraphicsPipelines),
    ENTRY(vkCreateComputePipelines),
    ENTRY(vkDestroyPipeline),
    ENTRY(vkCreatePipelineCache),
    ENTRY(vkDestroyPipelineCache),
    ENTRY(vkCreateRenderPass),
    ENTRY(vkCreateRenderPass2),
    ENTRY(vkDestroyRenderPass),
    ENTRY(vkCreateFramebuffer),
    ENTRY(vkDestroyFramebuffer),

    // Sampler / Descriptor
    ENTRY(vkCreateSampler),
    ENTRY(vkDestroySampler),
    ENTRY(vkCreateDescriptorSetLayout),
    ENTRY(vkDestroyDescriptorSetLayout),
    ENTRY(vkCreateDescriptorPool),
    ENTRY(vkDestroyDescriptorPool),
    ENTRY(vkResetDescriptorPool),
    ENTRY(vkAllocateDescriptorSets),
    ENTRY(vkFreeDescriptorSets),
    ENTRY(vkUpdateDescriptorSets),

    // Command pool / buffer
    ENTRY(vkCreateCommandPool),
    ENTRY(vkDestroyCommandPool),
    ENTRY(vkResetCommandPool),
    ENTRY(vkAllocateCommandBuffers),
    ENTRY(vkFreeCommandBuffers),
    ENTRY(vkBeginCommandBuffer),
    ENTRY(vkEndCommandBuffer),
    ENTRY(vkResetCommandBuffer),

    // Command recording
    ENTRY(vkCmdBeginRenderPass),
    ENTRY(vkCmdBeginRenderPass2),
    ENTRY(vkCmdEndRenderPass),
    ENTRY(vkCmdEndRenderPass2),
    ENTRY(vkCmdNextSubpass),
    ENTRY(vkCmdNextSubpass2),
    ENTRY(vkCmdBindPipeline),
    ENTRY(vkCmdSetViewport),
    ENTRY(vkCmdSetScissor),
    ENTRY(vkCmdDraw),
    ENTRY(vkCmdDrawIndexed),
    ENTRY(vkCmdBindDescriptorSets),
    ENTRY(vkCmdBindVertexBuffers),
    ENTRY(vkCmdBindIndexBuffer),
    ENTRY(vkCmdBindIndexBuffer2),
    {"vkCmdBindIndexBuffer2KHR", (PFN_vkVoidFunction)icd_vkCmdBindIndexBuffer2},

    // Proper mocks for display/debug query functions
    ENTRY(vkDebugReportMessageEXT),
    ENTRY(vkDestroyDebugReportCallbackEXT),
    ENTRY(vkCreateDebugReportCallbackEXT),
    ENTRY(vkGetDisplayPlaneSupportedDisplaysKHR),
    ENTRY(vkGetDisplayModePropertiesKHR),
    ENTRY(vkGetDisplayPlaneCapabilitiesKHR),
    ENTRY(vkGetDisplayModeProperties2KHR),
    ENTRY(vkGetDisplayPlaneCapabilities2KHR),
    ENTRY(vkReleaseDisplayEXT),
    ENTRY(vkGetPhysicalDeviceSurfaceCapabilities2EXT),
    ENTRY(vkGetDrmDisplayEXT),
    ENTRY(vkGetWinrtDisplayNV),
    ENTRY(vkGetPhysicalDeviceQueueFamilyPerformanceQueryPassesKHR),
    ENTRY(vkCmdCopyBuffer),
    {"vkCmdCopyBuffer2", (PFN_vkVoidFunction)icd_vkCmdCopyBuffer2},
    {"vkCmdCopyBuffer2KHR", (PFN_vkVoidFunction)icd_vkCmdCopyBuffer2},
    ENTRY(vkCmdCopyImage),
    ENTRY(vkCmdCopyImage2),
    {"vkCmdCopyImage2KHR", (PFN_vkVoidFunction)icd_vkCmdCopyImage2},
    ENTRY(vkCmdBlitImage),
    ENTRY(vkCmdBlitImage2),
    {"vkCmdBlitImage2KHR", (PFN_vkVoidFunction)icd_vkCmdBlitImage2},
    ENTRY(vkCmdCopyBufferToImage),
    {"vkCmdCopyBufferToImage2", (PFN_vkVoidFunction)icd_vkCmdCopyBufferToImage2},
    {"vkCmdCopyBufferToImage2KHR", (PFN_vkVoidFunction)icd_vkCmdCopyBufferToImage2},
    ENTRY(vkCmdCopyImageToBuffer),
    ENTRY(vkCmdCopyImageToBuffer2),
    {"vkCmdCopyImageToBuffer2KHR", (PFN_vkVoidFunction)icd_vkCmdCopyImageToBuffer2},
    ENTRY(vkCmdPipelineBarrier),
    ENTRY(vkCmdPipelineBarrier2),
    {"vkCmdPipelineBarrier2KHR", (PFN_vkVoidFunction)icd_vkCmdPipelineBarrier2},
    ENTRY(vkCmdClearColorImage),
    ENTRY(vkCmdClearDepthStencilImage),
    ENTRY(vkCmdClearAttachments),
    ENTRY(vkCmdSetStencilReference),
    ENTRY(vkCmdSetStencilCompareMask),
    ENTRY(vkCmdSetStencilWriteMask),
    ENTRY(vkCmdSetBlendConstants),
    ENTRY(vkCmdPushConstants),
    ENTRY(vkCmdDispatch),
    ENTRY(vkCmdDispatchIndirect),
    ENTRY(vkCmdFillBuffer),
    ENTRY(vkCmdUpdateBuffer),
    ENTRY(vkCmdResolveImage),
    ENTRY(vkCmdSetEvent),
    ENTRY(vkCmdResetEvent),
    ENTRY(vkCmdSetEvent2),
    ENTRY(vkCmdResetEvent2),
    ENTRY(vkCmdWriteTimestamp),
    ENTRY(vkCmdWriteTimestamp2),
    ENTRY(vkCmdBeginQuery),
    ENTRY(vkCmdEndQuery),
    ENTRY(vkCmdResetQueryPool),
    ENTRY(vkCmdCopyQueryPoolResults),

    // Vulkan 1.3 dynamic rendering / dynamic state
    ENTRY(vkCmdBeginRendering),
    ENTRY(vkCmdEndRendering),
    ENTRY(vkCmdSetCullMode),
    ENTRY(vkCmdSetFrontFace),
    ENTRY(vkCmdSetPrimitiveTopology),
    ENTRY(vkCmdSetViewportWithCount),
    {"vkCmdSetViewportWithCountEXT", (PFN_vkVoidFunction)icd_vkCmdSetViewportWithCount},
    ENTRY(vkCmdSetScissorWithCount),
    {"vkCmdSetScissorWithCountEXT", (PFN_vkVoidFunction)icd_vkCmdSetScissorWithCount},
    {"vkCmdSetCullModeEXT", (PFN_vkVoidFunction)icd_vkCmdSetCullMode},
    {"vkCmdSetFrontFaceEXT", (PFN_vkVoidFunction)icd_vkCmdSetFrontFace},
    {"vkCmdSetPrimitiveTopologyEXT", (PFN_vkVoidFunction)icd_vkCmdSetPrimitiveTopology},
    {"vkCmdSetDepthTestEnableEXT", (PFN_vkVoidFunction)icd_vkCmdSetDepthTestEnable},
    {"vkCmdSetDepthWriteEnableEXT", (PFN_vkVoidFunction)icd_vkCmdSetDepthWriteEnable},
    {"vkCmdSetDepthCompareOpEXT", (PFN_vkVoidFunction)icd_vkCmdSetDepthCompareOp},
    {"vkCmdSetDepthBoundsTestEnableEXT", (PFN_vkVoidFunction)icd_vkCmdSetDepthBoundsTestEnable},
    {"vkCmdSetStencilTestEnableEXT", (PFN_vkVoidFunction)icd_vkCmdSetStencilTestEnable},
    {"vkCmdSetStencilOpEXT", (PFN_vkVoidFunction)icd_vkCmdSetStencilOp},
    {"vkCmdSetRasterizerDiscardEnableEXT", (PFN_vkVoidFunction)icd_vkCmdSetRasterizerDiscardEnable},
    {"vkCmdSetDepthBiasEnableEXT", (PFN_vkVoidFunction)icd_vkCmdSetDepthBiasEnable},
    {"vkCmdSetPrimitiveRestartEnableEXT", (PFN_vkVoidFunction)icd_vkCmdSetPrimitiveRestartEnable},
    ENTRY(vkCmdSetDepthTestEnable),
    ENTRY(vkCmdSetDepthWriteEnable),
    ENTRY(vkCmdSetDepthCompareOp),
    ENTRY(vkCmdSetDepthBoundsTestEnable),
    ENTRY(vkCmdSetStencilTestEnable),
    ENTRY(vkCmdSetStencilOp),
    ENTRY(vkCmdSetRasterizerDiscardEnable),
    ENTRY(vkCmdSetDepthBias),
    ENTRY(vkCmdSetDepthBiasEnable),
    ENTRY(vkCmdSetPrimitiveRestartEnable),
    ENTRY(vkCmdBindVertexBuffers2),
    ENTRY(vkCmdSetDepthBounds),
    ENTRY(vkCmdDrawIndirect),
    ENTRY(vkCmdDrawIndexedIndirect),

    // Descriptor update template
    ENTRY(vkCreateDescriptorUpdateTemplate),
    ENTRY(vkDestroyDescriptorUpdateTemplate),
    ENTRY(vkUpdateDescriptorSetWithTemplate),
    // Bind descriptor sets v2 (Vulkan 1.4 / VK_KHR_maintenance6)
    {"vkCmdBindDescriptorSets2KHR", (PFN_vkVoidFunction)icd_vkCmdBindDescriptorSets2KHR},
    {"vkCmdBindDescriptorSets2", (PFN_vkVoidFunction)icd_vkCmdBindDescriptorSets2KHR},
    // Push descriptors — DXVK uses this instead of alloc+update+bind
    {"vkCmdPushDescriptorSetKHR", (PFN_vkVoidFunction)icd_vkCmdPushDescriptorSetKHR},
    {"vkCmdPushDescriptorSet", (PFN_vkVoidFunction)icd_vkCmdPushDescriptorSetKHR},
    {"vkCmdPushDescriptorSet2KHR", (PFN_vkVoidFunction)icd_vkCmdPushDescriptorSetKHR},
    {"vkCmdPushDescriptorSet2", (PFN_vkVoidFunction)icd_vkCmdPushDescriptorSetKHR},
    {"vkCmdPushDescriptorSetWithTemplateKHR", (PFN_vkVoidFunction)icd_vkCmdPushDescriptorSetWithTemplateKHR},
    {"vkCmdPushDescriptorSetWithTemplate", (PFN_vkVoidFunction)icd_vkCmdPushDescriptorSetWithTemplateKHR},
    {"vkCmdPushDescriptorSetWithTemplate2KHR", (PFN_vkVoidFunction)icd_vkCmdPushDescriptorSetWithTemplateKHR},
    {"vkCmdPushDescriptorSetWithTemplate2", (PFN_vkVoidFunction)icd_vkCmdPushDescriptorSetWithTemplateKHR},

    // Private data
    ENTRY(vkCreatePrivateDataSlot),
    ENTRY(vkDestroyPrivateDataSlot),
    ENTRY(vkSetPrivateData),
    ENTRY(vkGetPrivateData),

    // Sync
    ENTRY(vkCreateSemaphore),
    ENTRY(vkDestroySemaphore),
    ENTRY(vkCreateEvent),     ENTRY(vkDestroyEvent),
    ENTRY(vkSetEvent),        ENTRY(vkResetEvent),
    ENTRY(vkGetEventStatus),  ENTRY(vkGetEventStatusKHR),
    ENTRY(vkCmdWaitEvents),   ENTRY(vkCmdWaitEvents2),
    ENTRY(vkCreateFence),
    ENTRY(vkDestroyFence),
    ENTRY(vkWaitForFences),
    ENTRY(vkResetFences),
    ENTRY(vkGetFenceStatus),
    ENTRY(vkQueueSubmit),
    ENTRY(vkQueueSubmit2),

    // Additional DXVK queries
    ENTRY(vkGetPhysicalDeviceExternalSemaphoreProperties),
    ENTRY(vkGetPhysicalDeviceSparseImageFormatProperties2),
    ENTRY(vkGetPhysicalDeviceSurfaceCapabilities2KHR),
    ENTRY(vkGetPhysicalDeviceSurfaceFormats2KHR),
    ENTRY(vkGetPhysicalDeviceWin32PresentationSupportKHR),
    ENTRY(vkCmdBeginDebugUtilsLabelEXT),
    ENTRY(vkCmdEndDebugUtilsLabelEXT),
    ENTRY(vkCmdInsertDebugUtilsLabelEXT),
    ENTRY(vkCreateDebugUtilsMessengerEXT),
    ENTRY(vkDestroyDebugUtilsMessengerEXT),
    ENTRY(vkSubmitDebugUtilsMessageEXT),
    ENTRY(vkGetPhysicalDeviceSurfacePresentModes2EXT),
    ENTRY(vkReleaseSwapchainImagesEXT),

    // Event / Query (core entries above at Sync section)
    ENTRY(vkCreateQueryPool),
    ENTRY(vkDestroyQueryPool),
    ENTRY(vkGetQueryPoolResults),
    ENTRY(vkResetQueryPool),
};

#undef ENTRY

// Generic stub — log when called so we know which unimplemented function DXVK invokes
// VK_NVX_image_view_handle: DXVK uses this to get ImageView handles for descriptor binding.
// We return the ICD-assigned imageView ID as the handle. Also triggers vkCreateImageView
// forwarding that DXVK would otherwise bypass.
static uint32_t VKAPI_CALL icd_vkGetImageViewHandleNVX(VkDevice, const void* pInfo) {
    // VkImageViewHandleInfoNVX: sType, pNext, imageView, descriptorType, sampler
    struct ImageViewHandleInfoNVX {
        VkStructureType sType; const void* pNext;
        VkImageView imageView; VkDescriptorType descriptorType; VkSampler sampler;
    };
    auto* info = static_cast<const ImageViewHandleInfoNVX*>(pInfo);
    return (uint32_t)(uint64_t)info->imageView; // return the ICD handle ID
}
static VkResult VKAPI_CALL icd_vkGetImageViewAddressNVX(VkDevice, VkImageView view, void* pProps) {
    // VkImageViewAddressPropertiesNVX: sType, pNext, deviceAddress, size
    struct ImageViewAddrProps { VkStructureType sType; void* pNext; VkDeviceAddress addr; VkDeviceSize size; };
    auto* props = static_cast<ImageViewAddrProps*>(pProps);
    props->addr = (uint64_t)view;
    props->size = 0;
    return VK_SUCCESS;
}

// --- Counted stub functions: 128 pre-generated, each with its own atomic counter ---
// Each stub increments its counter and returns VK_SUCCESS. lookupFunc assigns
// one index per unique unimplemented function name. Diagnostic dump prints
// non-zero counts every 300 frames to reveal which stubs DXVK is hitting.
std::atomic<uint64_t> s_stubCounts[STUB_SLOTS]{};
const char*           s_stubNames[STUB_SLOTS]{};
static std::atomic<int>      s_stubNextIdx{0};

// Counted stub functions stub_0() through stub_127().
// C preprocessor ## cannot evaluate arithmetic before token-paste, so we
// expand each literal explicitly in groups of 8.
#define STUB(N) static VkResult VKAPI_CALL stub_##N() { s_stubCounts[N]++; return VK_SUCCESS; }
// clang-format off
STUB(  0) STUB(  1) STUB(  2) STUB(  3) STUB(  4) STUB(  5) STUB(  6) STUB(  7)
STUB(  8) STUB(  9) STUB( 10) STUB( 11) STUB( 12) STUB( 13) STUB( 14) STUB( 15)
STUB( 16) STUB( 17) STUB( 18) STUB( 19) STUB( 20) STUB( 21) STUB( 22) STUB( 23)
STUB( 24) STUB( 25) STUB( 26) STUB( 27) STUB( 28) STUB( 29) STUB( 30) STUB( 31)
STUB( 32) STUB( 33) STUB( 34) STUB( 35) STUB( 36) STUB( 37) STUB( 38) STUB( 39)
STUB( 40) STUB( 41) STUB( 42) STUB( 43) STUB( 44) STUB( 45) STUB( 46) STUB( 47)
STUB( 48) STUB( 49) STUB( 50) STUB( 51) STUB( 52) STUB( 53) STUB( 54) STUB( 55)
STUB( 56) STUB( 57) STUB( 58) STUB( 59) STUB( 60) STUB( 61) STUB( 62) STUB( 63)
STUB( 64) STUB( 65) STUB( 66) STUB( 67) STUB( 68) STUB( 69) STUB( 70) STUB( 71)
STUB( 72) STUB( 73) STUB( 74) STUB( 75) STUB( 76) STUB( 77) STUB( 78) STUB( 79)
STUB( 80) STUB( 81) STUB( 82) STUB( 83) STUB( 84) STUB( 85) STUB( 86) STUB( 87)
STUB( 88) STUB( 89) STUB( 90) STUB( 91) STUB( 92) STUB( 93) STUB( 94) STUB( 95)
STUB( 96) STUB( 97) STUB( 98) STUB( 99) STUB(100) STUB(101) STUB(102) STUB(103)
STUB(104) STUB(105) STUB(106) STUB(107) STUB(108) STUB(109) STUB(110) STUB(111)
STUB(112) STUB(113) STUB(114) STUB(115) STUB(116) STUB(117) STUB(118) STUB(119)
STUB(120) STUB(121) STUB(122) STUB(123) STUB(124) STUB(125) STUB(126) STUB(127)
// clang-format on
#undef STUB

static PFN_vkVoidFunction s_stubTable[STUB_SLOTS] = {
// clang-format off
#define P(N) reinterpret_cast<PFN_vkVoidFunction>(stub_##N),
P(  0) P(  1) P(  2) P(  3) P(  4) P(  5) P(  6) P(  7)
P(  8) P(  9) P( 10) P( 11) P( 12) P( 13) P( 14) P( 15)
P( 16) P( 17) P( 18) P( 19) P( 20) P( 21) P( 22) P( 23)
P( 24) P( 25) P( 26) P( 27) P( 28) P( 29) P( 30) P( 31)
P( 32) P( 33) P( 34) P( 35) P( 36) P( 37) P( 38) P( 39)
P( 40) P( 41) P( 42) P( 43) P( 44) P( 45) P( 46) P( 47)
P( 48) P( 49) P( 50) P( 51) P( 52) P( 53) P( 54) P( 55)
P( 56) P( 57) P( 58) P( 59) P( 60) P( 61) P( 62) P( 63)
P( 64) P( 65) P( 66) P( 67) P( 68) P( 69) P( 70) P( 71)
P( 72) P( 73) P( 74) P( 75) P( 76) P( 77) P( 78) P( 79)
P( 80) P( 81) P( 82) P( 83) P( 84) P( 85) P( 86) P( 87)
P( 88) P( 89) P( 90) P( 91) P( 92) P( 93) P( 94) P( 95)
P( 96) P( 97) P( 98) P( 99) P(100) P(101) P(102) P(103)
P(104) P(105) P(106) P(107) P(108) P(109) P(110) P(111)
P(112) P(113) P(114) P(115) P(116) P(117) P(118) P(119)
P(120) P(121) P(122) P(123) P(124) P(125) P(126) P(127)
// clang-format on
#undef P
};

// Fallback stub for when STUB_SLOTS is exhausted (extremely unlikely)
static VkResult VKAPI_CALL stub_overflow() { return VK_SUCCESS; }

static PFN_vkVoidFunction lookupFunc(const char* pName) {
    for (const auto& e : g_funcTable) {
        if (strcmp(e.name, pName) == 0)
            return e.func;
    }

    // Try stripping KHR/EXT suffix and look up core version
    std::string name(pName);
    for (const char* suffix : {"KHR", "EXT"}) {
        size_t slen = strlen(suffix);
        if (name.size() > slen && name.compare(name.size() - slen, slen, suffix) == 0) {
            std::string coreName = name.substr(0, name.size() - slen);
            for (const auto& e : g_funcTable) {
                if (coreName == e.name)
                    return e.func;
            }
        }
    }

    // Instance-level query functions: return nullptr
    static const char* nullPrefixes[] = {
        "vkEnumeratePhysicalDevice",
        "vkGetPhysicalDeviceDisplay", "vkGetPhysicalDeviceVideo",
        "vkGetPhysicalDeviceCooperative", "vkGetPhysicalDeviceOptical",
        "vkGetPhysicalDeviceMultisample", "vkGetPhysicalDeviceCalibrate",
        "vkGetPhysicalDeviceExternal", "vkGetPhysicalDevicePresent",
        "vkGetPhysicalDeviceTool", "vkGetPhysicalDeviceFragment",
        "vkGetPhysicalDeviceSupported",
        "vkCreateDisplay", "vkCreateHeadless",
        "vkAcquireDrm", "vkAcquireWinrt",
        "vkCopyMemoryToImage", "vkCopyImageToMemory", "vkCopyImageToImage",
        "vkTransitionImageLayout",
        nullptr
    };
    for (const char** p = nullPrefixes; *p; p++) {
        if (strncmp(pName, *p, strlen(*p)) == 0)
            return nullptr;
    }

    // vkGetEventStatus: DXVK polls this in a busy loop. The g_funcTable
    // ENTRY now resolves it to icd_vkGetEventStatus which returns VK_EVENT_SET.
    // This check is a safety net in case the KHR suffix fallback doesn't match.

    // Allocate a counted stub slot for this function name
    int idx = s_stubNextIdx.fetch_add(1, std::memory_order_relaxed);
    if (idx < STUB_SLOTS) {
        s_stubNames[idx] = _strdup(pName);
        return s_stubTable[idx];
    }
    icdDbg((std::string("[ICD] Stub overflow: ") + pName).c_str());
    return reinterpret_cast<PFN_vkVoidFunction>(stub_overflow);
}

// --- ICD entry points ---
extern "C" {

__declspec(dllexport) PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char* pName) {
    icdDbg(pName ? pName : "(null)");
    return lookupFunc(pName);
}

__declspec(dllexport) PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
    return lookupFunc(pName);
}

__declspec(dllexport) VkResult VKAPI_CALL
vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* pVersion) {
    icdDbg("NegotiateLoaderICDInterfaceVersion: enter");
    if (*pVersion > 5) *pVersion = 5;
    icdDbg("NegotiateLoaderICDInterfaceVersion: done");
    return VK_SUCCESS;
}

__declspec(dllexport) PFN_vkVoidFunction VKAPI_CALL
vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char* pName) {
    // For physical device commands, return our implementation
    return lookupFunc(pName);
}

} // extern "C"
