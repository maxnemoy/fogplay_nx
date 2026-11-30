#pragma once
#include "features/vkplay/domain/models.hpp"
#include <atomic>
#include <utility>

namespace fog::vkplay {
enum class StopOutcome { Pending, Confirmed, Unconfirmed };
// One receipt belongs to one transport generation and its exact durable intent.
// Confirmation becomes visible only after the adapter has joined its worker.
class StopReceipt {
public:
    StopReceipt(std::uint64_t generation, PendingLaunch expected)
        : generation(generation), expected(std::move(expected)) {}
    const std::uint64_t generation;
    const PendingLaunch expected;
    StopOutcome outcome() const noexcept { return outcome_.load(std::memory_order_acquire); }
    void publishJoined(bool confirmed) noexcept {
        auto pending = StopOutcome::Pending;
        outcome_.compare_exchange_strong(pending, confirmed ? StopOutcome::Confirmed : StopOutcome::Unconfirmed,
            std::memory_order_release, std::memory_order_relaxed);
    }
private:
    std::atomic<StopOutcome> outcome_{StopOutcome::Pending};
};
}
