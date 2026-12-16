#pragma once

#include <atomic>
#include <cstdint>

// Tracks the client's outstanding framebuffer update requests. A server must
// not start a framebuffer response unless at least one request is pending.
class RfbUpdateRequestTracker {
public:
    void RequestUpdate() {
        uint32_t pending = pending_.load(std::memory_order_relaxed);
        while (pending != UINT32_MAX &&
               !pending_.compare_exchange_weak(pending, pending + 1,
                                               std::memory_order_release,
                                               std::memory_order_relaxed)) {
        }
    }

    void Reset() {
        pending_.store(0, std::memory_order_release);
    }

    bool HasPendingRequest() const {
        return pending_.load(std::memory_order_acquire) != 0;
    }

    uint32_t PendingRequestCount() const {
        return pending_.load(std::memory_order_acquire);
    }

    bool CompleteOneRequest() {
        uint32_t pending = pending_.load(std::memory_order_acquire);
        while (pending != 0) {
            if (pending_.compare_exchange_weak(pending, pending - 1,
                                               std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

private:
    std::atomic<uint32_t> pending_{0};
};
