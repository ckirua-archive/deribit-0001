#pragma once

#include "deribit/market.hpp"
#include "deribit/strategy.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace deribit {

// A transport-independent projection of an order used by the reconciler.  The
// label is deliberately supplied by the caller because OrderState does not
// carry exchange client labels.
struct ManagedOrderView {
    std::string order_id;
    std::string instrument_name;
    OrderSide side{OrderSide::Buy};
    std::string label;
    PriceUsd price_usd{0.0};
    QuantityUsd amount_usd{0.0};
    bool post_only{false};
    OrderStatus status{OrderStatus::Unknown};
};

struct ReconcilerConfig {
    // Labels generated for quote layers are, by default, mm-bid-N/mm-ask-N.
    // Orders whose labels do not begin with this prefix are never managed.
    std::string managed_label_prefix{"mm-"};
};

enum class ReconcileAction : std::uint8_t {
    Cancel,
    Edit,
    Place,
};

struct ReconcileActionItem {
    ReconcileAction action{ReconcileAction::Cancel};
    std::string instrument_name;
    OrderSide side{OrderSide::Buy};
    std::string order_id;
    std::string label;
    PriceUsd price_usd{0.0};
    QuantityUsd amount_usd{0.0};
    bool post_only{false};
};

// Computes a complete, deterministic set of order mutations for one
// instrument.  This function only constructs data; it never talks to a
// transport or mutates either input.
[[nodiscard]] std::vector<ReconcileActionItem> reconcile_orders(
    std::span<const ManagedOrderView> live_orders, std::string_view instrument_name,
    const QuotePlan& desired, const ReconcilerConfig& config = {});

[[nodiscard]] inline std::vector<ReconcileActionItem> reconcile_orders(
    const std::vector<ManagedOrderView>& live_orders, std::string_view instrument_name,
    const QuotePlan& desired, const ReconcilerConfig& config = {}) {
    return reconcile_orders(std::span<const ManagedOrderView>(live_orders), instrument_name,
                            desired, config);
}

} // namespace deribit
