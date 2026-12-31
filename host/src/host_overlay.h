#pragma once
#include "vk_bootstrap.h"
#include "../../common/bridge_protocol.h"
#include <atomic>
#include <mutex>
#include <thread>

// One non-activating Win32 window per interactive client. Only its UI thread
// changes its position/visibility. All Vulkan calls run on the session worker.
class HostOverlay {
public:
    explicit HostOverlay(VulkanContext& vk) : vk_(vk) {}
    bool start(HWND vm);
    void stop();
    bool present(const bridge::OverlayFrame&, VkImage src, VkFormat, VkExtent2D);

private:
    VulkanContext& vk_;
    HWND vm_ = nullptr;
    HWND window_ = nullptr;
    DWORD vmPid_ = 0;
    std::thread ui_;
    std::atomic<bool> stopping_{false};
    std::mutex mutex_;
    bridge::OverlayFrame requested_{};
    ULONGLONG updated_ = 0;
    bool ready_ = false, painted_ = false, visible_ = false;
    void uiLoop();
    bool placement(const bridge::OverlayRect&, RECT&) const;

    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR chain_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkSemaphore acquired_ = VK_NULL_HANDLE;
    std::vector<VkImage> images_;
    std::vector<VkSemaphore> finished_;
    VkExtent2D extent_{};
    bool failed_ = false;
    uint64_t frames_ = 0, direct_ = 0;
    ULONGLONG lastRefresh_ = 0, lastStats_ = 0;
    bool init();
    bool resize(VkExtent2D size);
    void releaseChain();
    VkResult copyFrame(VkImage src, VkExtent2D);
};
