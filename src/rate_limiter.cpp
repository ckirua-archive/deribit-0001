#include "deribit/rate_limiter.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace deribit {

RateLimitConfig RateLimiter::normalize_config(RateLimitConfig config) noexcept {
    // A malformed rate is represented as zero, which keeps the limiter
    // fail-closed while retaining the caller's finite queue bound.
    if (!std::isfinite(config.sustained_requests_per_second) ||
        config.sustained_requests_per_second <= 0.0) {
        config.sustained_requests_per_second = 0.0;
    }
    config.critical_queue_reserve =
        std::min(config.critical_queue_reserve, config.max_queue_depth);
    return config;
}

RateLimiter::RateLimiter(RateLimitConfig config)
    : config_(normalize_config(config)) {
    if (config_.sustained_requests_per_second > 0.0 && config_.burst_capacity > 0 &&
        config_.max_queue_depth > 0) {
        tokens_ = static_cast<long double>(config_.burst_capacity);
    }
}

void RateLimiter::clamp_token_state() noexcept {
    if (config_.sustained_requests_per_second <= 0.0 || config_.burst_capacity == 0 ||
        config_.max_queue_depth == 0) {
        tokens_ = 0.0L;
        return;
    }
    tokens_ = std::clamp(tokens_, 0.0L,
                         static_cast<long double>(config_.burst_capacity));
}

void RateLimiter::reconfigure(RateLimitConfig config, time_point now) {
    // Materialize elapsed time under the old limits before replacing them.
    // advance() intentionally ignores timestamps older than last_update_.
    advance(now);
    config_ = normalize_config(config);
    clamp_token_state();
}

std::size_t RateLimiter::priority_index(RequestPriority priority) noexcept {
    const auto index = static_cast<std::size_t>(priority);
    return index < kPriorityCount ? index : kPriorityCount;
}

bool RateLimiter::is_critical(RequestPriority priority) noexcept {
    return priority == RequestPriority::Cancel || priority == RequestPriority::RiskCritical;
}

long double RateLimiter::tokens_at(time_point now) const noexcept {
    long double available = tokens_;
    if (now <= last_update_ || config_.sustained_requests_per_second <= 0.0 ||
        config_.burst_capacity == 0) {
        return available;
    }

    const auto elapsed = std::chrono::duration<long double>(now - last_update_).count();
    available += elapsed * static_cast<long double>(config_.sustained_requests_per_second);
    return std::min(available, static_cast<long double>(config_.burst_capacity));
}

void RateLimiter::advance(time_point now) noexcept {
    if (now <= last_update_) {
        return;
    }

    tokens_ = tokens_at(now);
    last_update_ = now;
}

bool RateLimiter::submit(const JsonRpcRequest& request,
                         RequestPriority priority,
                         time_point now) {
    const auto index = priority_index(priority);
    if (index >= kPriorityCount || config_.max_queue_depth == 0) {
        return false;
    }

    advance(now);

    // New orders fail closed when no unreserved token is currently available.
    // Other queued work may legitimately wait for a later refill.
    if (priority == RequestPriority::NewOrder &&
        tokens_ < static_cast<long double>(queues_[priority_index(RequestPriority::NewOrder)].size() + 1)) {
        return false;
    }

    if (queued_count_ >= config_.max_queue_depth) {
        return false;
    }

    if (is_critical(priority)) {
        // Critical work may consume the reserved slots, but never exceed the
        // hard queue bound.
    } else {
        const auto ordinary_limit = config_.max_queue_depth - config_.critical_queue_reserve;
        if (ordinary_count_ >= ordinary_limit) {
            return false;
        }
    }

    queues_[index].push_back(request);
    ++queued_count_;
    if (!is_critical(priority)) {
        ++ordinary_count_;
    }
    return true;
}

std::vector<JsonRpcRequest> RateLimiter::drain(time_point now) {
    advance(now);

    std::vector<JsonRpcRequest> admitted;
    if (queued_count_ == 0 || config_.burst_capacity == 0 ||
        config_.sustained_requests_per_second <= 0.0 ||
        config_.max_queue_depth == 0) {
        return admitted;
    }

    const auto capacity = static_cast<long double>(config_.burst_capacity);
    while (queued_count_ != 0 && tokens_ + 1.0e-12L >= 1.0L) {
        for (std::size_t index = 0; index < kPriorityCount; ++index) {
            if (queues_[index].empty()) {
                continue;
            }

            admitted.push_back(std::move(queues_[index].front()));
            queues_[index].pop_front();
            --queued_count_;
            if (!is_critical(static_cast<RequestPriority>(index))) {
                --ordinary_count_;
            }
            tokens_ -= 1.0L;
            if (tokens_ < 0.0L) {
                tokens_ = 0.0L;
            }
            break;
        }
    }

    if (tokens_ > capacity) {
        tokens_ = capacity;
    }
    return admitted;
}

std::optional<RateLimiter::time_point> RateLimiter::next_wakeup(time_point now) const noexcept {
    if (queued_count_ == 0) {
        return std::nullopt;
    }

    const auto effective_now = std::max(now, last_update_);
    const auto available = tokens_at(effective_now);
    if (available + 1.0e-12L >= 1.0L) {
        return effective_now;
    }
    if (config_.sustained_requests_per_second <= 0.0 || config_.burst_capacity == 0 ||
        config_.max_queue_depth == 0) {
        return std::nullopt;
    }

    const auto seconds = (1.0L - available) /
                         static_cast<long double>(config_.sustained_requests_per_second);
    const auto nanos = std::ceil(seconds * 1'000'000'000.0L);
    using Rep = clock::duration::rep;
    if (!(nanos >= 1.0L) || nanos > static_cast<long double>(std::numeric_limits<Rep>::max())) {
        return std::nullopt;
    }

    const auto wait = clock::duration{static_cast<Rep>(nanos)};
    if (effective_now > time_point::max() - wait) {
        return std::nullopt;
    }
    return effective_now + wait;
}

void RateLimiter::clear() noexcept {
    for (auto& queue : queues_) {
        queue.clear();
    }
    queued_count_ = 0;
    ordinary_count_ = 0;
}

}  // namespace deribit
