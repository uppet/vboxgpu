#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

// Optional data path for a trusted, private VirtualBox scratch share. The TCP
// stream orders every message, including in-band fallbacks. Each request has
// exactly one response. A slot cannot be reused until its response is read.
class BulkChannel {
    static constexpr uint32_t slots = 4;
    static constexpr uint32_t defaultStride = 16u << 20;
    static constexpr uint32_t uploadStride = 40u << 20;
    static constexpr uint32_t flag = 0x80000000u;
    struct File {
        HANDLE h = INVALID_HANDLE_VALUE;
        std::string owned;
        uint32_t stride = defaultStride;
        ~File() {
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            if (!owned.empty()) DeleteFileA(owned.c_str());
        }
        bool open(const char* root, uint64_t token, char lane, bool create) {
            char name[48];
            snprintf(name, sizeof(name), "\\vg-%016llx-%c.tmp", (unsigned long long)token, lane);
            std::string path = std::string(root) + name;
            h = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                create ? CREATE_NEW : OPEN_EXISTING, FILE_ATTRIBUTE_TEMPORARY, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            if (create) {
                owned = path;
                // Some x86 games submit 24-36 MiB of textures in one batch.
                // Expand only the upload lane of paired, opt-in game launches.
                if (lane == 'u' && getenv("VBOXGPU_LARGE_UPLOADS"))
                    stride = uploadStride;
                if (SetFilePointer(h, slots*stride, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER ||
                    !SetEndOfFile(h)) return false;
            }
            DWORD high = 0;
            const DWORD bytes = GetFileSize(h, &high);
            if (!create && lane == 'u' && bytes == slots * uploadStride)
                stride = uploadStride;
            return high == 0 && bytes == slots * stride;
        }
        bool seek(uint32_t seq) {
            return SetFilePointer(h, seq%slots*stride, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER;
        }
    } tx, rx;
    bool active = false, server = false;
    uint32_t sent = 0;
    std::atomic<uint32_t> received{0};
public:
    static constexpr uint32_t hello = 0x32424756;
    bool open(uint64_t token, bool host) {
        auto root = getenv("VBOXGPU_BULK_DIR");
        server = host;
        active = root && *root && token && tx.open(root, token, host ? 'd' : 'u', host)
            && rx.open(root, token, host ? 'u' : 'd', host);
        return active;
    }
    bool send(SOCKET s, const uint8_t* data, size_t size) {
        if (!active) return tcp_send_framed(s, data, size);
        if (!server) {
            auto start = GetTickCount64();
            while (sent - received.load() >= slots) {
                if (GetTickCount64() - start > 10000) return false;
                Sleep(1);
            }
        }
        const auto seq = sent++;
        if (size >= 8192 && size <= tx.stride && tx.seek(seq)) {
            DWORD n = 0;
            if (WriteFile(tx.h, data, DWORD(size), &n, nullptr) && n == size) {
                uint32_t len = flag | uint32_t(size);
                return tcp_send_all(s, reinterpret_cast<uint8_t*>(&len), 4);
            }
        }
        return tcp_send_framed(s, data, size);
    }
    bool recv(SOCKET s, uint8_t* data, size_t capacity, size_t& got) {
        if (!active) return tcp_recv_framed(s, data, capacity, got);
        uint32_t len = 0;
        if (!tcp_recv_all(s, reinterpret_cast<uint8_t*>(&len), 4)) return false;
        got = len & ~flag;
        if (got > capacity) return false;
        if (len & flag) {
            DWORD n = 0;
            if (!got || got > rx.stride || !rx.seek(received.load()) ||
                !ReadFile(rx.h, data, DWORD(got), &n, nullptr) || n != got) return false;
        } else if (!tcp_recv_all(s, data, got)) return false;
        ++received;
        return true;
    }
};
