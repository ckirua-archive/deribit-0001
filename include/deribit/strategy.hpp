#pragma once

#include "deribit/market.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <vector>
#include <utility>
namespace deribit {


enum class BollingerDecision {
    Disabled,
    Warmup,
    Quote,
    NoTrade,
    HardCancel,
    Cancel = HardCancel
};
using BollingerGateDecision = BollingerDecision;

class BollingerState {
public:
    static constexpr std::size_t kMaximumWindow = 64;
    explicit BollingerState(std::size_t window = 20);

    bool add(double value) noexcept;
    void clear() noexcept;
    [[nodiscard]] bool ready() const noexcept { return count_ >= window_; }
    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    [[nodiscard]] std::size_t window() const noexcept { return window_; }
    [[nodiscard]] double mean() const noexcept;
    [[nodiscard]] double deviation() const noexcept;
    [[nodiscard]] double lower_band() const noexcept;
    [[nodiscard]] double upper_band() const noexcept;

private:
    std::array<double, kMaximumWindow> values_{};
    std::size_t next_{0};
    std::size_t count_{0};
    std::size_t window_{20};
};

class BollingerGate {
public:
    static constexpr double kNoTradeThreshold = 0.45;
    static constexpr double kHardCancelThreshold = 0.55;

    explicit BollingerGate(std::size_t window = 20) : state_(window) {}

    [[nodiscard]] BollingerDecision evaluate(double divided) const noexcept;
    [[nodiscard]] BollingerDecision update(double value) noexcept;
    [[nodiscard]] BollingerDecision add(double value) noexcept { return update(value); }
    void clear() noexcept;
    [[nodiscard]] const BollingerState& state() const noexcept { return state_; }
    [[nodiscard]] BollingerDecision decision() const noexcept { return decision_; }

private:
    BollingerState state_;
    BollingerDecision decision_{BollingerDecision::Warmup};
};

struct QuoteOrder {
    OrderSide side{OrderSide::Buy};
    PriceUsd price_usd{0.0};
    QuantityUsd amount_usd{0.0};
    bool post_only{true};
};

struct QuotePlan {
    std::vector<QuoteOrder> bids;
    std::vector<QuoteOrder> asks;

    [[nodiscard]] bool empty() const noexcept { return bids.empty() && asks.empty(); }
    void clear() noexcept {
        bids.clear();
        asks.clear();
    }
};

struct QuotePlanningInput {
    const InstrumentMetadata* instrument{nullptr};
    const OrderBook* book{nullptr};
    const EffectiveBbo* effective_bbo{nullptr};
    const BollingerGate* bollinger_gate{nullptr};
    QuantityBtc account_equity_btc{0.0};
    QuantityUsd position_amount_usd{0.0};
    PriceUsd reference_price_usd{0.0};
    double volatility_fraction{0.0};
    TimePoint now{};
    bool monitor_mode{true};
    double anchor_volatility_fraction{0.0};
    std::size_t universe_size{1};
    BollingerDecision bollinger_decision{BollingerDecision::Disabled};
};

struct QuotePlannerConfig {
    std::size_t max_layers{5};
    std::size_t requested_layers{5};
    double market_impact_fraction{0.00005}; // One-sided base spread.
    double risk_charge_per_vol_fraction{0.000025};
    double order_fraction_of_equity_btc{0.01};
    QuantityUsd minimum_order_usd{10.0};
    InventoryLimitConfig inventory;
};

class QuotePlanner {
public:
    explicit QuotePlanner(QuotePlannerConfig config = {});

    [[nodiscard]] QuotePlan plan(const QuotePlanningInput& input) const;
    [[nodiscard]] const QuotePlannerConfig& config() const noexcept { return config_; }

private:
    QuotePlannerConfig config_;
};

struct SpreadLegQuote {
    QuoteOrder order;
    QuantityBtc amount_btc{0.0};
};

struct SpreadQuotePlan {
    SpreadLegQuote dated;
    SpreadLegQuote perp;
    double basis_fraction{0.0};
    double delta_mismatch_btc{0.0};
};

[[nodiscard]] std::optional<SpreadQuotePlan> make_spread_quote_plan(
    const QuotePlanningInput& dated, const QuotePlanningInput& perp,
    double minimum_basis_fraction = 0.0005, double max_delta_mismatch_btc = 0.00002);

// Stateless convenience API for callers that do not need a planner object.
[[nodiscard]] QuotePlan make_quote_plan(const QuotePlanningInput& input,
                                        const QuotePlannerConfig& config = {});

} // namespace deribit
