#include "deribit/order_reconciler.hpp"
#include "deribit/rate_limiter.hpp"

#include <cassert>
#include <chrono>
#include <cmath>
#include <limits>
#include <string>
#include <initializer_list>
#include <utility>
#include <vector>

namespace {
using namespace deribit;
using namespace std::chrono_literals;

using TestClock = RateLimiter::clock;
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

void test_burst_and_sustained_refill() {
    const TestTime start{100s};
    RateLimitConfig config;
    config.sustained_requests_per_second = 2.0;
    config.burst_capacity = 3;
    config.max_queue_depth = 8;
    config.critical_queue_reserve = 0;
    RateLimiter limiter(config);

    for (JsonRpcId id = 1; id <= 5; ++id) {
        assert(limiter.submit(request(id), RequestPriority::Recovery, start));
    }
    assert(limiter.queued_count() == 5);
    assert_ids(limiter.drain(start), {1, 2, 3});
    assert(limiter.queued_count() == 2);

    // Ordinary work is admitted at the sustained rate after the initial burst.
    assert_ids(limiter.drain(start + 500ms), {4});
    assert_ids(limiter.drain(start + 1s), {5});
    assert(limiter.queued_count() == 0);

    // New orders fail closed while the bucket is empty and become admissible
    // exactly after a token has refilled.
    assert(!limiter.submit(request(6), RequestPriority::NewOrder, start + 1s));
    assert(limiter.submit(request(6), RequestPriority::NewOrder, start + 1500ms));
    assert_ids(limiter.drain(start + 1500ms), {6});
}

void test_bounded_queue_and_critical_reserve() {
    const TestTime start{200s};
    RateLimitConfig config;
    config.sustained_requests_per_second = 1.0;
    config.burst_capacity = 1;
    config.max_queue_depth = 3;
    config.critical_queue_reserve = 1;
    RateLimiter limiter(config);

    // The reserve leaves one hard queue slot unavailable to ordinary work.
    assert(limiter.submit(request(1), RequestPriority::Snapshot, start));
    assert(limiter.submit(request(2), RequestPriority::Edit, start));
    assert(!limiter.submit(request(3), RequestPriority::Recovery, start));
    assert(limiter.queued_count() == 2);

    assert(limiter.submit(request(4), RequestPriority::Cancel, start));
    assert(limiter.queued_count() == 3);
    assert(!limiter.submit(request(5), RequestPriority::RiskCritical, start));
    assert(limiter.queued_count() == 3);

    limiter.clear();
    assert(limiter.queued_count() == 0);
    assert(!limiter.next_wakeup(start).has_value());
}

void test_priority_and_fifo_drain_order() {
    const TestTime start{300s};
    RateLimitConfig config;
    config.sustained_requests_per_second = 1.0;
    config.burst_capacity = 5;
    config.max_queue_depth = 10;
    config.critical_queue_reserve = 0;
    RateLimiter limiter(config);

    assert(limiter.submit(request(10), RequestPriority::Snapshot, start));
    assert(limiter.submit(request(20), RequestPriority::Edit, start));
    assert(limiter.submit(request(30), RequestPriority::Recovery, start));
    assert(limiter.submit(request(40), RequestPriority::Cancel, start));
    assert(limiter.submit(request(41), RequestPriority::RiskCritical, start));
    assert_ids(limiter.drain(start), {40, 41, 30, 20, 10});
}

void test_wakeup_timing() {
    const TestTime start{400s};
    RateLimitConfig config;
    config.sustained_requests_per_second = 4.0;
    config.burst_capacity = 1;
    config.max_queue_depth = 4;
    config.critical_queue_reserve = 0;
    RateLimiter limiter(config);

    assert(limiter.submit(request(1), RequestPriority::Recovery, start));
    assert(limiter.drain(start).size() == 1);
    assert(limiter.submit(request(2), RequestPriority::Recovery, start));

    const auto wake = limiter.next_wakeup(start + 100ms);
    assert(wake.has_value());
    assert(*wake == start + 250ms);
    assert(limiter.next_wakeup(start + 250ms).value() == start + 250ms);
    assert_ids(limiter.drain(start + 250ms), {2});
    assert(!limiter.next_wakeup(start + 250ms).has_value());

    RateLimitConfig disabled;
    disabled.sustained_requests_per_second = 0.0;
    disabled.burst_capacity = 1;
    disabled.max_queue_depth = 2;
    disabled.critical_queue_reserve = 0;
    RateLimiter never(disabled);
    assert(never.submit(request(3), RequestPriority::Recovery, start));
    assert(!never.next_wakeup(start).has_value());
    assert(never.drain(start).empty());
}

ManagedOrderView live_order(std::string id, std::string instrument, OrderSide side,
                            std::string label, PriceUsd price, QuantityUsd amount,
                            bool post_only = true, OrderStatus status = OrderStatus::Open) {
    return ManagedOrderView{std::move(id), std::move(instrument), side, std::move(label),
                            price, amount, post_only, status};
}

QuoteOrder quote(OrderSide side, PriceUsd price, QuantityUsd amount, bool post_only = true) {
    return QuoteOrder{side, price, amount, post_only};
}

void test_reconciler_deterministic_cancel_edit_place_order() {
    QuotePlan desired;
    desired.bids = {quote(OrderSide::Buy, 100.0, 2.0),
                    quote(OrderSide::Buy, 99.0, 2.0)};
    desired.asks = {quote(OrderSide::Sell, 101.0, 2.0),
                    quote(OrderSide::Sell, 102.0, 3.0, false)};

    const std::vector<ManagedOrderView> live = {
        live_order("b0", "BTC-PERPETUAL", OrderSide::Buy, "mm-bid-0", 100.0, 2.0),
        live_order("b1", "BTC-PERPETUAL", OrderSide::Buy, "mm-bid-1", 98.0, 2.0),
        live_order("b1-duplicate", "BTC-PERPETUAL", OrderSide::Buy, "mm-bid-1", 97.0, 2.0),
        live_order("obsolete", "BTC-PERPETUAL", OrderSide::Buy, "mm-bid-9", 95.0, 2.0),
        live_order("a0", "BTC-PERPETUAL", OrderSide::Sell, "mm-ask-0", 101.0, 2.0),
        // These must not be touched by a BTC-PERPETUAL managed reconciliation.
        live_order("unmanaged", "BTC-PERPETUAL", OrderSide::Buy, "user-bid-1", 80.0, 2.0),
        live_order("other-instrument", "ETH-PERPETUAL", OrderSide::Sell, "mm-ask-1", 102.0, 3.0),
        live_order("closed", "BTC-PERPETUAL", OrderSide::Sell, "mm-ask-1", 102.0, 3.0,
                   true, OrderStatus::Filled),
    };

    const auto actions = reconcile_orders(live, "BTC-PERPETUAL", desired);
    assert(actions.size() == 4);

    assert(actions[0].action == ReconcileAction::Cancel);
    assert(actions[0].order_id == "b1-duplicate");
    assert(actions[0].label == "mm-bid-1");
    assert(actions[1].action == ReconcileAction::Cancel);
    assert(actions[1].order_id == "obsolete");

    assert(actions[2].action == ReconcileAction::Edit);
    assert(actions[2].order_id == "b1");
    assert(actions[2].label == "mm-bid-1");
    assert(actions[2].side == OrderSide::Buy);
    assert(actions[2].price_usd == 99.0);
    assert(actions[2].amount_usd == 2.0);
    assert(actions[2].post_only);

    assert(actions[3].action == ReconcileAction::Place);
    assert(actions[3].order_id.empty());
    assert(actions[3].label == "mm-ask-1");
    assert(actions[3].side == OrderSide::Sell);
    assert(actions[3].price_usd == 102.0);
    assert(actions[3].amount_usd == 3.0);
    assert(!actions[3].post_only);
}

void test_reconciler_empty_and_invalid_plans_fail_closed() {
    const std::vector<ManagedOrderView> stale = {
        live_order("stale", "BTC-PERPETUAL", OrderSide::Buy, "mm-bid-0", 90.0, 1.0),
    };

    QuotePlan empty;
    assert(reconcile_orders(stale, "BTC-PERPETUAL", empty).empty());
    assert(reconcile_orders(stale, "", empty).empty());

    QuotePlan invalid_side;
    invalid_side.bids.push_back(quote(OrderSide::Sell, 100.0, 1.0));
    assert(reconcile_orders(stale, "BTC-PERPETUAL", invalid_side).empty());

    QuotePlan invalid_value;
    invalid_value.bids.push_back(
        quote(OrderSide::Buy, std::numeric_limits<double>::quiet_NaN(), 1.0));
    assert(reconcile_orders(stale, "BTC-PERPETUAL", invalid_value).empty());

    QuotePlan partially_invalid;
    partially_invalid.bids.push_back(quote(OrderSide::Buy, 100.0, 1.0));
    partially_invalid.asks.push_back(quote(OrderSide::Sell, 101.0, 0.0));
    assert(reconcile_orders(stale, "BTC-PERPETUAL", partially_invalid).empty());

    ReconcilerConfig no_prefix;
    no_prefix.managed_label_prefix.clear();
    QuotePlan valid;
    valid.bids.push_back(quote(OrderSide::Buy, 100.0, 1.0));
    assert(reconcile_orders(stale, "BTC-PERPETUAL", valid, no_prefix).empty());
}

}  // namespace

int main() {
    test_burst_and_sustained_refill();
    test_bounded_queue_and_critical_reserve();
    test_priority_and_fifo_drain_order();
    test_wakeup_timing();
    test_reconciler_deterministic_cancel_edit_place_order();
    test_reconciler_empty_and_invalid_plans_fail_closed();
    return 0;
}
