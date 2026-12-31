#include "host_overlay.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <future>

namespace {
LRESULT CALLBACK overlayProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_CLOSE || msg == WM_ERASEBKGND) return 1;
    return DefWindowProcW(hwnd, msg, w, l);
}

// A separate, click-through owned popup leaves both Vulkan images and the
// real host cursor untouched. Cache the native arrow once on the UI thread.
struct MenuArrow {
    HWND hwnd = nullptr;
    POINT hotspot{}, last{};
    bool shown = false;

    bool init(HWND owner) {
        HCURSOR arrow = LoadCursor(nullptr, IDC_ARROW);
        ICONINFO icon{};
        if (!arrow || !GetIconInfo(arrow, &icon)) return false;
        hotspot = {LONG(icon.xHotspot), LONG(icon.yHotspot)};
        DeleteObject(icon.hbmMask);
        if (icon.hbmColor) DeleteObject(icon.hbmColor);

        auto instance = GetModuleHandleW(nullptr);
        WNDCLASSW cls{};
        cls.hInstance = instance;
        cls.lpfnWndProc = overlayProc;
        cls.lpszClassName = L"VBoxGpuMenuArrow";
        RegisterClassW(&cls);
        hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW |
            WS_EX_NOACTIVATE, cls.lpszClassName, L"", WS_POPUP,
            0, 0, 1, 1, owner, nullptr, instance, nullptr);
        if (!hwnd) return false;

        SIZE size{GetSystemMetrics(SM_CXCURSOR), GetSystemMetrics(SM_CYCURSOR)};
        HDC screen = GetDC(nullptr);
        HDC dc = CreateCompatibleDC(screen);
        HBITMAP bitmap = CreateCompatibleBitmap(screen, size.cx, size.cy);
        HGDIOBJ old = SelectObject(dc, bitmap);
        constexpr COLORREF key = RGB(1, 1, 1);
        HBRUSH bg = CreateSolidBrush(key);
        POINT origin{};
        bool ok = screen && old && bg &&
            DrawIconEx(dc, 0, 0, arrow, size.cx, size.cy, 0, bg, DI_NORMAL) &&
            UpdateLayeredWindow(hwnd, screen, nullptr, &size, dc, &origin, key, nullptr, ULW_COLORKEY);
        if (old) SelectObject(dc, old);
        DeleteObject(bg);
        DeleteObject(bitmap);
        DeleteDC(dc);
        ReleaseDC(nullptr, screen);
        return ok;
    }

    bool update(bool visible, POINT pt) {
        pt.x -= hotspot.x;
        pt.y -= hotspot.y;
        if (visible) {
            if (shown && last.x == pt.x && last.y == pt.y) return true;
            if (!SetWindowPos(hwnd, HWND_TOP, pt.x, pt.y, 0, 0, SWP_NOACTIVATE |
                              SWP_NOOWNERZORDER | SWP_NOSIZE | SWP_SHOWWINDOW)) return false;
            last = pt;
        } else if (shown) {
            ShowWindow(hwnd, SW_HIDE);
        }
        if (shown != visible)
            fprintf(stderr, "[Overlay] arrow %s\n", visible ? "visible" : "hidden");
        shown = visible;
        return true;
    }
};

// At 100% scale Qt nests the display and its viewport at identical bounds.
// Reject conflicting matches, clipped/scrolling guests and scaled views.
struct Viewport {
    LONG width, height;
    RECT rect{};
    bool found = false, ambiguous = false;
};
BOOL CALLBACK findView(HWND child, LPARAM param) {
    auto& view = *reinterpret_cast<Viewport*>(param);
    RECT r{};
    if (!IsWindowVisible(child) || !GetClientRect(child, &r) ||
        r.right != view.width || r.bottom != view.height) return TRUE;
    MapWindowPoints(child, nullptr, reinterpret_cast<POINT*>(&r), 2);
    if (view.found && !EqualRect(&r, &view.rect)) view.ambiguous = true;
    view.rect = r;
    view.found = true;
    return TRUE;
}
}

bool HostOverlay::placement(const bridge::OverlayRect& g, RECT& target) const {
    DWORD pid = 0;
    if (!g.width || !IsWindow(window_) || GetForegroundWindow() != vm_ || IsIconic(vm_) ||
        !GetWindowThreadProcessId(vm_, &pid) || pid != vmPid_) return false;
    GUITHREADINFO gui{sizeof(gui)};
    if (!GetGUIThreadInfo(0, &gui) || (gui.flags & (GUI_INMOVESIZE | GUI_INMENUMODE)))
        return false;
    Viewport view{LONG(g.desktopWidth), LONG(g.desktopHeight)};
    EnumChildWindows(vm_, findView, reinterpret_cast<LPARAM>(&view));
    if (!view.found || view.ambiguous) return false;
    RECT client{}, clip{};
    if (!GetClientRect(vm_, &client)) return false;
    MapWindowPoints(vm_, nullptr, reinterpret_cast<POINT*>(&client), 2);
    if (!IntersectRect(&clip, &client, &view.rect) || !EqualRect(&clip, &view.rect))
        return false;
    target = {g.x, g.y, g.x + LONG(g.width), g.y + LONG(g.height)};
    OffsetRect(&target, view.rect.left, view.rect.top);
    // Avoid placing the overlay above a VirtualBox popup or another top-level
    // window. The popup is never TOPMOST and never owns a capture or focus.
    for (LONG x : {target.left, target.right-1})
        for (LONG y : {target.top, target.bottom-1}) {
            HWND hit = WindowFromPoint({x,y});
            if (hit != window_ && GetAncestor(hit, GA_ROOT) != vm_) return false;
        }
    return true;
}

void HostOverlay::uiLoop() {
    RECT last{};
    bool shown = false;
    MenuArrow arrow;
    bool arrowReady = arrow.init(window_);
    while (!stopping_) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        bridge::OverlayFrame frame;
        ULONGLONG stamp;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            frame = requested_;
            stamp = updated_;
        }
        RECT dest{};
        const auto& g = frame.rect;
        bool ok = GetTickCount64() - stamp < 350 && placement(g, dest) &&
                  (!frame.hasArrow() || arrowReady);
        if (ok && !EqualRect(&dest, &last)) {
            ok = SetWindowPos(window_, nullptr, dest.left, dest.top, g.width, g.height,
                              SWP_NOACTIVATE | SWP_NOZORDER) != FALSE;
            if (ok) last = dest;
        }
        bool show = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (memcmp(&requested_.rect, &g, sizeof(g)) != 0) ok = false;
            ready_ = ok;
            if (!ok) painted_ = false;
            show = ok && painted_;
        }
        if (show && shown) {
            // If the window manager ever rejects the z order, keep the
            // live guest image underneath instead of showing stale pixels.
            HWND next = GetWindow(window_, GW_HWNDNEXT);
            for (int i = 0; next && next != vm_ && i < 256; ++i)
                next = GetWindow(next, GW_HWNDNEXT);
            if (next != vm_ || !IsWindowVisible(window_)) show = false;
        }
        if (show != shown) {
            if (show) {
                show = SetWindowPos(window_, nullptr, 0, 0, 0, 0,
                    SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW) != FALSE;
            } else ShowWindow(window_, SW_HIDE);
            shown = show;
            fprintf(stderr, "[Overlay] %s rect=%ld,%ld %ux%u\n",
                    shown ? "visible" : "fallback", last.left, last.top, g.width, g.height);
            std::lock_guard<std::mutex> lock(mutex_);
            visible_ = shown;
        }
        POINT pt{};
        if (shown && frame.hasArrow())
            pt = {dest.left + frame.arrowX, dest.top + frame.arrowY};
        if (!arrow.update(shown && frame.hasArrow(), pt)) {
            arrowReady = false;
            arrow.update(false, {});
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 12, QS_ALLINPUT);
    }
    DestroyWindow(window_);
}

bool HostOverlay::start(HWND vm) {
    vm_ = vm;
    if (!vm || !GetWindowThreadProcessId(vm, &vmPid_)) return false;
    std::promise<bool> result;
    auto future = result.get_future();
    ui_ = std::thread([this, &result] {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        WNDCLASSW cls{};
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpfnWndProc = overlayProc;
        cls.lpszClassName = L"VBoxGpuHostOverlay";
        RegisterClassW(&cls);
        // The VM owns this popup. Otherwise reactivating Qt can raise the
        // VM over the overlay even when IsWindowVisible still reports true.
        // WS_EX_LAYERED + WS_EX_TRANSPARENT passes input to other processes.
        window_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW |
            WS_EX_NOACTIVATE, cls.lpszClassName, L"VBoxGPU Overlay", WS_POPUP,
            0, 0, 1, 1, vm_, nullptr, cls.hInstance, nullptr);
        if (!window_ || !SetLayeredWindowAttributes(window_, 0, 255, LWA_ALPHA)) {
            if (window_) DestroyWindow(window_);
            result.set_value(false);
            return;
        }
        result.set_value(true);
        uiLoop();
    });
    if (!future.get() || !init()) {
        fprintf(stderr, "[Overlay] WSI unavailable, using guest display\n");
        return false;
    }
    fprintf(stderr, "[Overlay] tracking vm=%p pid=%lu\n", vm_, vmPid_);
    return true;
}

bool HostOverlay::init() {
    VkWin32SurfaceCreateInfoKHR win{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    win.hinstance = GetModuleHandleW(nullptr);
    win.hwnd = window_;
    if (vkCreateWin32SurfaceKHR(vk_.instance, &win, nullptr, &surface_) != VK_SUCCESS)
        return false;
    VkBool32 supported = VK_FALSE;
    if (vkGetPhysicalDeviceSurfaceSupportKHR(vk_.physicalDevice, vk_.graphicsFamily,
            surface_, &supported) != VK_SUCCESS || !supported) return false;
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = vk_.graphicsFamily;
    if (vkCreateCommandPool(vk_.device, &pool, nullptr, &pool_) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cb.commandPool = pool_;
    cb.commandBufferCount = 1;
    cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    return vkAllocateCommandBuffers(vk_.device, &cb, &cmd_) == VK_SUCCESS &&
           vkCreateFence(vk_.device, &fence, nullptr, &fence_) == VK_SUCCESS &&
           vkCreateSemaphore(vk_.device, &sem, nullptr, &acquired_) == VK_SUCCESS;
}

void HostOverlay::releaseChain() {
    if (!chain_) return;
    vkQueueWaitIdle(vk_.graphicsQueue);
    for (auto s : finished_) vkDestroySemaphore(vk_.device, s, nullptr);
    finished_.clear();
    images_.clear();
    vkDestroySwapchainKHR(vk_.device, chain_, nullptr);
    chain_ = VK_NULL_HANDLE;
}

void HostOverlay::stop() {
    if (!ui_.joinable()) return;
    releaseChain();
    vkDestroyCommandPool(vk_.device, pool_, nullptr);
    vkDestroyFence(vk_.device, fence_, nullptr);
    vkDestroySemaphore(vk_.device, acquired_, nullptr);
    vkDestroySurfaceKHR(vk_.instance, surface_, nullptr);
    stopping_ = true;
    ui_.join();
    fprintf(stderr, "[Overlay] total=%llu presented=%llu\n",
            (unsigned long long)frames_, (unsigned long long)direct_);
}

bool HostOverlay::resize(VkExtent2D size) {
    VkSurfaceCapabilitiesKHR caps{};
    auto gpu = vk_.physicalDevice;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface_, &caps) != VK_SUCCESS ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        !(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ||
        caps.currentExtent.width != size.width || caps.currentExtent.height != size.height)
        return false;
    uint32_t n = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface_, &n, nullptr) != VK_SUCCESS || !n)
        return false;
    std::vector<VkSurfaceFormatKHR> fmts(n);
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface_, &n, fmts.data()) != VK_SUCCESS)
        return false;
    auto f = std::find_if(fmts.begin(), fmts.end(), [](auto fmt) {
        return fmt.format == VK_FORMAT_B8G8R8A8_UNORM &&
               fmt.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    });
    if (f == fmts.end()) return false;
    releaseChain();
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = surface_;
    info.minImageCount = caps.minImageCount + 1;
    if (caps.maxImageCount && info.minImageCount > caps.maxImageCount)
        info.minImageCount = caps.maxImageCount;
    info.imageFormat = f->format;
    info.imageColorSpace = f->colorSpace;
    info.imageExtent = size;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    // Keep vsync as the default. For interactive tests allow an explicit
    // unsynced mode on drivers which support it, with a safe FIFO fallback.
    const char* unsynced = getenv("VBOXGPU_OVERLAY_IMMEDIATE");
    if (unsynced && !strcmp(unsynced, "1")) {
        uint32_t count = 0;
        if (vkGetPhysicalDeviceSurfacePresentModesKHR(gpu, surface_, &count, nullptr) == VK_SUCCESS && count) {
            std::vector<VkPresentModeKHR> modes(count);
            if (vkGetPhysicalDeviceSurfacePresentModesKHR(gpu, surface_, &count, modes.data()) == VK_SUCCESS) {
                for (uint32_t i = 0; i < count; ++i)
                    if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) info.presentMode = modes[i];
            }
        }
    }
    info.clipped = VK_TRUE;
    VkSwapchainKHR created = VK_NULL_HANDLE;
    if (vkCreateSwapchainKHR(vk_.device, &info, nullptr, &created) != VK_SUCCESS) {
        if (info.presentMode == VK_PRESENT_MODE_FIFO_KHR) return false;
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        if (vkCreateSwapchainKHR(vk_.device, &info, nullptr, &created) != VK_SUCCESS) return false;
    }
    chain_ = created;
    if (vkGetSwapchainImagesKHR(vk_.device, chain_, &n, nullptr) != VK_SUCCESS || !n)
        return false;
    images_.resize(n);
    if (vkGetSwapchainImagesKHR(vk_.device, chain_, &n, images_.data()) != VK_SUCCESS)
        return false;
    finished_.resize(n);
    VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto& s : finished_)
        if (vkCreateSemaphore(vk_.device, &sem, nullptr, &s) != VK_SUCCESS) return false;
    extent_ = size;
    fprintf(stderr, "[Overlay] swapchain %ux%u images=%u mode=%s\n", size.width, size.height,
            n, info.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "IMMEDIATE" : "FIFO");
    return true;
}

VkResult HostOverlay::copyFrame(VkImage src, VkExtent2D size) {
    // One in-flight transfer. A presentation semaphore belongs to each WSI
    // image, so it cannot be re-signalled before presentation consumed it.
    auto dev = vk_.device;
    VkResult vr = vkWaitForFences(dev, 1, &fence_, VK_TRUE, 50000000);
    if (vr != VK_SUCCESS) return vr;
    uint32_t i;
    vr = vkAcquireNextImageKHR(dev, chain_, 16000000, acquired_, VK_NULL_HANDLE, &i);
    if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) return vr;
    if ((vr = vkResetCommandBuffer(cmd_, 0)) != VK_SUCCESS) return vr;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if ((vr = vkBeginCommandBuffer(cmd_, &begin)) != VK_SUCCESS) return vr;
    VkImageMemoryBarrier b[2]{};
    for (auto& barrier : b) {
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    b[0].image = src;
    b[0].oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b[1].image = images_[i];
    b[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 2, b);
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {size.width, size.height, 1};
    vkCmdCopyImage(cmd_, src, b[0].newLayout, images_[i], b[1].newLayout, 1, &copy);
    for (auto& barrier : b) {
        barrier.srcAccessMask = barrier.dstAccessMask;
        barrier.dstAccessMask = 0;
        barrier.oldLayout = barrier.newLayout;
        barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    }
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, nullptr, 0, nullptr, 2, b);
    if ((vr = vkEndCommandBuffer(cmd_)) != VK_SUCCESS) return vr;
    if ((vr = vkResetFences(dev, 1, &fence_)) != VK_SUCCESS) return vr;
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = submit.signalSemaphoreCount = submit.commandBufferCount = 1;
    submit.pWaitDstStageMask = &stage;
    submit.pWaitSemaphores = &acquired_;
    submit.pCommandBuffers = &cmd_;
    submit.pSignalSemaphores = &finished_[i];
    if ((vr = vkQueueSubmit(vk_.graphicsQueue, 1, &submit, fence_)) != VK_SUCCESS) return vr;
    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = present.swapchainCount = 1;
    present.pWaitSemaphores = &finished_[i];
    present.pSwapchains = &chain_;
    present.pImageIndices = &i;
    return vkQueuePresentKHR(vk_.graphicsQueue, &present);
}

bool HostOverlay::present(const bridge::OverlayFrame& frame, VkImage src, VkFormat fmt, VkExtent2D size) {
    const auto now = GetTickCount64();
    const auto& r = frame.rect;
    ++frames_;
    if (now - lastStats_ >= 1000) {
        fprintf(stderr, "[Overlay] frames=%llu presented=%llu guest=%d,%d %ux%u\n",
                (unsigned long long)frames_, (unsigned long long)direct_,
                r.x, r.y, r.width, r.height);
        lastStats_ = now;
    }
    if (failed_) return false;
    bool valid = (fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB) &&
        r.width && r.height && r.width == size.width && r.height == size.height &&
        r.x >= 0 && r.y >= 0 && r.desktopWidth <= 16384 && r.desktopHeight <= 16384 &&
        uint64_t(r.x) + r.width <= r.desktopWidth && uint64_t(r.y) + r.height <= r.desktopHeight;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        updated_ = now;
        // Cursor motion must not invalidate the surface or force a readback.
        if (!valid || memcmp(&requested_.rect, &r, sizeof(r)))
            painted_ = ready_ = false;
        requested_ = valid ? frame : bridge::OverlayFrame{};
        if (!ready_) return false;
    }
    if (!chain_ || extent_.width != size.width || extent_.height != size.height) {
        if (!resize(size)) {
            fprintf(stderr, "[Overlay] unsupported surface, reverting to guest\n");
            failed_ = true;
        }
    }
    VkResult vr = failed_ ? VK_ERROR_INITIALIZATION_FAILED : copyFrame(src, size);
    if (vr == VK_ERROR_OUT_OF_DATE_KHR) releaseChain();
    else if (vr != VK_TIMEOUT && vr != VK_NOT_READY &&
             vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
        fprintf(stderr, "[Overlay] WSI error %d, reverting to guest\n", int(vr));
        failed_ = true;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
        painted_ = false;
        return false;
    }
    ++direct_;
    painted_ = ready_;
    // Keep a recent guest image underneath for popups and paused clients.
    if (!visible_ || !ready_ || now - lastRefresh_ >= 500) {
        lastRefresh_ = now;
        return false;
    }
    return true;
}
