#pragma once

#include "deribit/json_rpc.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>
#include <vector>

namespace deribit {

// Lower enum values are dispatched first. Cancel and RiskCritical intentionally
// share a tier so either kind of risk-reducing request is FIFO with the other.
enum class RequestPriority : unsigned char {
    Cancel = 0,
    RiskCritical = Cancel,
    Recovery = 1,
    Edit = 2,
    NewOrder = 3,
    Snapshot = 4,
};

struct RateLimitConfig {
    // A non-positive or non-finite rate disables admission. The bucket is
    // initially full and is capped at burst_capacity tokens.
    double sustained_requests_per_second{10.0};
    std::size_t burst_capacity{10};
    std::size_t max_queue_depth{128};

    // Slots reserved inside max_queue_depth for cancel/risk-critical work.
    // Keeping this bounded prevents ordinary new orders from crowding out a
    // cancellation while retaining a hard queue bound.
    std::size_t critical_queue_reserve{1};
};

class RateLimiter {
public:
    using clock = std::chrono::steady_clock;
    using time_point = clock::time_point;

    explicit RateLimiter(RateLimitConfig config = {});
    // Replaces the limits without dropping queued requests. The timestamp is
    // sampled monotonically: an older timestamp cannot move the bucket clock
    // backwards.
    void reconfigure(RateLimitConfig config, time_point now);
    // Copies request into the bounded queue. The caller retains its request
    // object. New orders cannot consume the reserved critical queue slots and
    // are rejected when no current unreserved bucket token is available.
    [[nodiscard]] bool submit(const JsonRpcRequest& request,
                              RequestPriority priority,
                              time_point now);

    // Advances the token bucket and returns requests admitted at now. Results
    // are ordered strictly by priority and FIFO within each priority tier.
    [[nodiscard]] std::vector<JsonRpcRequest> drain(time_point now);

    // Returns now when queued work can be sent immediately, the first time at
    // which a token is expected otherwise, or nullopt when no queued work can
    // ever be admitted under the current configuration.
    [[nodiscard]] std::optional<time_point> next_wakeup(time_point now) const noexcept;

    [[nodiscard]] std::size_t queued_count() const noexcept { return queued_count_; }
    void clear() noexcept;

    [[nodiscard]] const RateLimitConfig& config() const noexcept { return config_; }

private:
    static constexpr std::size_t kPriorityCount = 5;
    using Queue = std::deque<JsonRpcRequest>;

    [[nodiscard]] static std::size_t priority_index(RequestPriority priority) noexcept;
    [[nodiscard]] static bool is_critical(RequestPriority priority) noexcept;
    [[nodiscard]] long double tokens_at(time_point now) const noexcept;
    [[nodiscard]] static RateLimitConfig normalize_config(RateLimitConfig config) noexcept;
    void clamp_token_state() noexcept;

    void advance(time_point now) noexcept;

    RateLimitConfig config_;
    std::array<Queue, kPriorityCount> queues_;
    std::size_t queued_count_{0};
    std::size_t ordinary_count_{0};
    long double tokens_{0.0L};
    time_point last_update_{};
};

using RateLimitClock = RateLimiter::clock;
using RateLimitTimePoint = RateLimiter::time_point;

}  // namespace deribit
