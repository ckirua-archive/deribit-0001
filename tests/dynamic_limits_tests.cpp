#include "deribit/rate_limiter.hpp"

#include <cassert>
#include <chrono>
#include <initializer_list>
#include <limits>
#include <vector>

namespace {
using namespace deribit;
using namespace std::chrono_literals;

using TestTime = RateLimiter::time_point;

JsonRpcRequest request(JsonRpcId id) {
    return JsonRpcRequest{id, "private/test", Json{{"id", id}}};
}

void assert_ids(const std::vector<JsonRpcRequest>& requests,
                std::initializer_list<JsonRpcId> expected) {
    assert(requests.size() == expected.size());
    std::size_t index = 0;
    for (const auto id : expected) {
        assert(requests[index].id == id);
        ++index;
    }
}

void test_tighter_reconfigure_clamps_caps_and_tokens() {
    const TestTime start{500s};
    RateLimitConfig local;
    local.sustained_requests_per_second = 100.0;
    local.burst_capacity = 10;
    local.max_queue_depth = 12;
    local.critical_queue_reserve = 0;
    RateLimiter limiter(local);

    // Exhaust the initial bucket, then let the old configuration refill it.
    for (JsonRpcId id = 1; id <= 10; ++id) {
        assert(limiter.submit(request(id), RequestPriority::Recovery, start));
    }
    assert_ids(limiter.drain(start), {1, 2, 3, 4, 5, 6, 7, 8, 9, 10});

    // This represents a tighter account-summary-derived limit.  Reconfigure at
    // a fixed point where the old bucket would have been full; the new burst
    // must still cap the available tokens.
    RateLimitConfig remote;
    remote.sustained_requests_per_second = 2.0;
    remote.burst_capacity = 3;
    remote.max_queue_depth = local.max_queue_depth;
    remote.critical_queue_reserve = local.critical_queue_reserve;
    const auto reconfigured_at = start + 1s;
    limiter.reconfigure(remote, reconfigured_at);

    assert(limiter.config().sustained_requests_per_second == 2.0);
    assert(limiter.config().burst_capacity == 3);
    assert(limiter.config().sustained_requests_per_second <=
           local.sustained_requests_per_second);
    assert(limiter.config().burst_capacity <= local.burst_capacity);

    for (JsonRpcId id = 11; id <= 15; ++id) {
        assert(limiter.submit(request(id), RequestPriority::Recovery, reconfigured_at));
    }
    assert_ids(limiter.drain(reconfigured_at), {11, 12, 13});
    assert(limiter.queued_count() == 2);
}

void test_reconfigure_preserves_existing_queue_and_bounds_new_work() {
    const TestTime start{600s};
    RateLimitConfig initial;
    initial.sustained_requests_per_second = 4.0;
    initial.burst_capacity = 4;
    initial.max_queue_depth = 4;
    initial.critical_queue_reserve = 1;
    RateLimiter limiter(initial);

    // Fill all ordinary slots, then the one reserved critical slot.
    assert(limiter.submit(request(20), RequestPriority::Recovery, start));
    assert(limiter.submit(request(21), RequestPriority::Edit, start));
    assert(limiter.submit(request(22), RequestPriority::Snapshot, start));
    assert(limiter.submit(request(23), RequestPriority::Cancel, start));
    assert(limiter.queued_count() == 4);

    RateLimitConfig tighter = initial;
    tighter.sustained_requests_per_second = 1.0;
    tighter.burst_capacity = 1;
    tighter.max_queue_depth = 2;
    tighter.critical_queue_reserve = 1;
    limiter.reconfigure(tighter, start + 1s);

    // Reconfiguration must not silently drop work that was already accepted.
    assert(limiter.queued_count() == 4);
    // A reduced queue cap prevents any additional ordinary or critical work.
    assert(!limiter.submit(request(24), RequestPriority::Snapshot, start + 1s));
    assert(!limiter.submit(request(25), RequestPriority::Cancel, start + 1s));
    assert(limiter.queued_count() == 4);
}

void test_invalid_and_zero_reconfigure_fails_closed() {
    const TestTime start{700s};
    RateLimitConfig initial;
    initial.sustained_requests_per_second = 2.0;
    initial.burst_capacity = 2;
    initial.max_queue_depth = 4;
    initial.critical_queue_reserve = 0;
    RateLimiter limiter(initial);

    assert(limiter.submit(request(30), RequestPriority::Recovery, start));
    assert(limiter.submit(request(31), RequestPriority::Recovery, start));

    RateLimitConfig malformed = initial;
    malformed.sustained_requests_per_second =
        std::numeric_limits<double>::quiet_NaN();
    const auto malformed_at = start + 1s;
    limiter.reconfigure(malformed, malformed_at);
    assert(limiter.config().sustained_requests_per_second == 0.0);
    assert(limiter.drain(malformed_at).empty());
    assert(limiter.queued_count() == 2);
    assert(!limiter.next_wakeup(malformed_at).has_value());
    // New orders cannot bypass a disabled bucket.
    assert(!limiter.submit(request(32), RequestPriority::NewOrder, malformed_at));

    RateLimitConfig zero;
    zero.sustained_requests_per_second = 1.0;
    zero.burst_capacity = 0;
    zero.max_queue_depth = 0;
    zero.critical_queue_reserve = 0;
    const auto zero_at = start + 2s;
    limiter.reconfigure(zero, zero_at);
    assert(limiter.config().burst_capacity == 0);
    assert(limiter.config().max_queue_depth == 0);
    assert(!limiter.submit(request(33), RequestPriority::Recovery, zero_at));
    assert(limiter.drain(zero_at).empty());
    assert(limiter.queued_count() == 2);
    assert(!limiter.next_wakeup(zero_at).has_value());
}

void test_priority_and_fifo_survive_reconfigure() {
    const TestTime start{800s};
    RateLimitConfig initial;
    initial.sustained_requests_per_second = 5.0;
    initial.burst_capacity = 8;
    initial.max_queue_depth = 8;
    initial.critical_queue_reserve = 1;
    RateLimiter limiter(initial);

    assert(limiter.submit(request(10), RequestPriority::Snapshot, start));
    assert(limiter.submit(request(20), RequestPriority::Edit, start));
    assert(limiter.submit(request(30), RequestPriority::Recovery, start));
    assert(limiter.submit(request(40), RequestPriority::Cancel, start));
    assert(limiter.submit(request(41), RequestPriority::RiskCritical, start));

    RateLimitConfig remote = initial;
    remote.sustained_requests_per_second = 0.5;
    remote.burst_capacity = 5;
    limiter.reconfigure(remote, start);

    // Cancel and risk-critical share a FIFO tier; every tier still precedes
    // lower-priority work after a runtime limit replacement.
    assert_ids(limiter.drain(start), {40, 41, 30, 20, 10});
    assert(limiter.queued_count() == 0);
}

}  // namespace

int main() {
    // Engine account-summary parsing is private and exposes no pure derivation
    // helper; these tests intentionally cover the public limiter contract only.
    test_tighter_reconfigure_clamps_caps_and_tokens();
    test_reconfigure_preserves_existing_queue_and_bounds_new_work();
    test_invalid_and_zero_reconfigure_fails_closed();
    test_priority_and_fifo_survive_reconfigure();
    return 0;
}
