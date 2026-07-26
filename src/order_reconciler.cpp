#include "deribit/order_reconciler.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace deribit {
namespace {

struct DesiredOrder {
    OrderSide side;
    std::string label;
    PriceUsd price_usd;
    QuantityUsd amount_usd;
    bool post_only;
};

[[nodiscard]] bool valid_quote_order(const QuoteOrder& order, OrderSide expected_side) noexcept {
    return order.side == expected_side && std::isfinite(order.price_usd) &&
           std::isfinite(order.amount_usd) && order.price_usd > 0.0 &&
           order.amount_usd > 0.0;
}

[[nodiscard]] bool same_order(const ManagedOrderView& current,
                              const DesiredOrder& desired) noexcept {
    return current.side == desired.side && current.price_usd == desired.price_usd &&
           current.amount_usd == desired.amount_usd &&
           current.post_only == desired.post_only;
}

[[nodiscard]] int side_rank(OrderSide side) noexcept {
    return side == OrderSide::Buy ? 0 : 1;
}

[[nodiscard]] ReconcileActionItem cancel_action(const ManagedOrderView& order) {
    return ReconcileActionItem{ReconcileAction::Cancel,
                               order.instrument_name,
                               order.side,
                               order.order_id,
                               order.label,
                               order.price_usd,
                               order.amount_usd,
                               order.post_only};
}

[[nodiscard]] ReconcileActionItem edit_action(const ManagedOrderView& current,
                                              const DesiredOrder& desired) {
    return ReconcileActionItem{ReconcileAction::Edit,
                               current.instrument_name,
                               desired.side,
                               current.order_id,
                               desired.label,
                               desired.price_usd,
                               desired.amount_usd,
                               desired.post_only};
}

[[nodiscard]] ReconcileActionItem place_action(std::string_view instrument_name,
                                               const DesiredOrder& desired) {
    return ReconcileActionItem{ReconcileAction::Place,
                               std::string(instrument_name),
                               desired.side,
                               {},
                               desired.label,
                               desired.price_usd,
                               desired.amount_usd,
                               desired.post_only};
}

} // namespace

std::vector<ReconcileActionItem> reconcile_orders(
    std::span<const ManagedOrderView> live_orders, std::string_view instrument_name,
    const QuotePlan& desired, const ReconcilerConfig& config) {
    // An empty plan is intentionally a no-op.  In particular, it must not
    // turn a temporary strategy/synchronization gap into mass cancellation.
    if (instrument_name.empty() || config.managed_label_prefix.empty() || desired.empty()) {
        return {};
    }

    std::vector<DesiredOrder> desired_orders;
    desired_orders.reserve(desired.bids.size() + desired.asks.size());

    // Validate the complete plan before considering live orders.  Returning a
    // no-op for a malformed plan is the safe behavior for a pure planner.
    for (std::size_t layer = 0; layer < desired.bids.size(); ++layer) {
        const auto& quote = desired.bids[layer];
        if (!valid_quote_order(quote, OrderSide::Buy)) {
            return {};
        }
        desired_orders.push_back(DesiredOrder{OrderSide::Buy,
                                              config.managed_label_prefix + "bid-" +
                                                  std::to_string(layer),
                                              quote.price_usd,
                                              quote.amount_usd,
                                              quote.post_only});
    }
    for (std::size_t layer = 0; layer < desired.asks.size(); ++layer) {
        const auto& quote = desired.asks[layer];
        if (!valid_quote_order(quote, OrderSide::Sell)) {
            return {};
        }
        desired_orders.push_back(DesiredOrder{OrderSide::Sell,
                                              config.managed_label_prefix + "ask-" +
                                                  std::to_string(layer),
                                              quote.price_usd,
                                              quote.amount_usd,
                                              quote.post_only});
    }

    std::vector<const ManagedOrderView*> managed;
    managed.reserve(live_orders.size());
    for (const auto& order : live_orders) {
        if ((order.status != OrderStatus::Open &&
             order.status != OrderStatus::PartiallyFilled) ||
            order.instrument_name != instrument_name ||
            order.label.size() < config.managed_label_prefix.size() ||
            order.label.compare(0, config.managed_label_prefix.size(),
                                config.managed_label_prefix) != 0) {
            continue;
        }
        managed.push_back(&order);
    }

    std::sort(managed.begin(), managed.end(), [](const auto* lhs, const auto* rhs) {
        const int lhs_side = side_rank(lhs->side);
        const int rhs_side = side_rank(rhs->side);
        if (lhs_side != rhs_side) {
            return lhs_side < rhs_side;
        }
        if (lhs->label != rhs->label) {
            return lhs->label < rhs->label;
        }
        if (lhs->order_id != rhs->order_id) {
            return lhs->order_id < rhs->order_id;
        }
        if (lhs->price_usd != rhs->price_usd) {
            return lhs->price_usd < rhs->price_usd;
        }
        if (lhs->amount_usd != rhs->amount_usd) {
            return lhs->amount_usd < rhs->amount_usd;
        }
        return lhs->post_only < rhs->post_only;
    });

    std::vector<const ManagedOrderView*> matches(desired_orders.size(), nullptr);
    std::vector<ReconcileActionItem> actions;
    actions.reserve(managed.size() + desired_orders.size());

    // Live orders are traversed in their canonical order, making cancellation
    // order independent of the map/container used by the caller.
    for (const auto* order : managed) {
        std::size_t desired_index = desired_orders.size();
        for (std::size_t index = 0; index < desired_orders.size(); ++index) {
            const auto& candidate = desired_orders[index];
            if (candidate.side == order->side && candidate.label == order->label) {
                desired_index = index;
                break;
            }
        }

        if (desired_index == desired_orders.size() || matches[desired_index] != nullptr) {
            actions.push_back(cancel_action(*order));
        } else {
            matches[desired_index] = order;
        }
    }

    // All cancels were emitted above.  Edits and placements follow desired
    // layer order (bid layers, then ask layers), which is deterministic.
    for (std::size_t index = 0; index < desired_orders.size(); ++index) {
        const auto& target = desired_orders[index];
        const auto* current = matches[index];
        if (current == nullptr) {
            continue;
        }
        if (!same_order(*current, target)) {
            actions.push_back(edit_action(*current, target));
        }
    }
    for (std::size_t index = 0; index < desired_orders.size(); ++index) {
        if (matches[index] == nullptr) {
            actions.push_back(place_action(instrument_name, desired_orders[index]));
        }
    }

    return actions;
}

} // namespace deribit
