#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace deribit {

using PriceUsd = double;
using QuantityUsd = double;
using QuantityBtc = double;
using ChangeId = std::uint64_t;
using TimePoint = std::chrono::system_clock::time_point;

struct BookLevel {
    PriceUsd price_usd{0.0};
    QuantityUsd amount_usd{0.0};

    friend bool operator==(const BookLevel&, const BookLevel&) = default;
};

enum class BookSide { Bid, Ask };

struct BookLevelChange {
    BookSide side{BookSide::Bid};
    PriceUsd price_usd{0.0};
    QuantityUsd amount_usd{0.0}; // Zero removes the level.
};

struct BookSnapshot {
    ChangeId change_id{0};
    std::vector<BookLevel> bids;
    std::vector<BookLevel> asks;
};

struct BookChange {
    ChangeId change_id{0};
    ChangeId prev_change_id{0};
    std::vector<BookLevelChange> changes;
};

class OrderBook {
public:
    bool apply_snapshot(const BookSnapshot& snapshot);
    bool apply_change(const BookChange& change);
    void clear() noexcept;

    [[nodiscard]] bool synchronized() const noexcept { return synchronized_; }
    [[nodiscard]] ChangeId change_id() const noexcept { return change_id_; }
    [[nodiscard]] const std::vector<BookLevel>& bids() const noexcept { return bids_; }
    [[nodiscard]] const std::vector<BookLevel>& asks() const noexcept { return asks_; }
    [[nodiscard]] std::optional<BookLevel> best_bid() const;
    [[nodiscard]] std::optional<BookLevel> best_ask() const;

private:
    static bool valid_level(const BookLevel& level) noexcept;
    static void sort_levels(std::vector<BookLevel>& levels, BookSide side);
    static bool apply_level(std::vector<BookLevel>& levels, const BookLevel& change,
                            BookSide side);

    ChangeId change_id_{0};
    bool synchronized_{false};
    std::vector<BookLevel> bids_;
    std::vector<BookLevel> asks_;
};

enum class InstrumentKind { Unknown, Future, Spot, Option };

struct InstrumentMetadata {
    std::string instrument_name;
    InstrumentKind kind{InstrumentKind::Unknown};
    std::string base_currency;
    std::string quote_currency;
    PriceUsd tick_size_usd{0.0};
    QuantityUsd contract_size_usd{0.0};
    QuantityUsd min_trade_amount_usd{0.0};
    QuantityUsd lot_size_usd{0.0};
    std::string settlement_currency;
    std::string settlement_type;
    TimePoint expiration{};
    bool active{false};

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] bool expired(TimePoint now) const noexcept;
};

enum class OrderSide { Buy, Sell };
enum class OrderStatus {
    Unknown,
    Open,
    PartiallyFilled,
    Partial = PartiallyFilled,
    Filled,
    Cancelled,
    Rejected,
    Expired,
    Invalidated
};

struct OrderState {
    std::string order_id;
    std::string instrument_name;
    OrderSide side{OrderSide::Buy};
    PriceUsd price_usd{0.0};
    QuantityUsd amount_usd{0.0};
    QuantityUsd filled_amount_usd{0.0};
    bool post_only{false};
    OrderStatus status{OrderStatus::Unknown};
};

struct EffectiveBbo {
    std::optional<BookLevel> bid;
    std::optional<BookLevel> ask;

    [[nodiscard]] bool complete() const noexcept { return bid.has_value() && ask.has_value(); }
    [[nodiscard]] bool empty() const noexcept { return !bid && !ask; }
};

// The orders span is expected to contain managed orders. Orders for a different
// instrument are ignored when instrument_name is supplied.
[[nodiscard]] EffectiveBbo effective_bbo(const OrderBook& book,
                                          std::span<const OrderState> managed_orders,
                                          std::string_view instrument_name = {});
[[nodiscard]] inline EffectiveBbo effective_bbo(
    const OrderBook& book, const std::vector<OrderState>& managed_orders,
    std::string_view instrument_name = {}) {
    return effective_bbo(book, std::span<const OrderState>(managed_orders), instrument_name);
}
[[nodiscard]] EffectiveBbo effective_bbo(const OrderBook& book,
                                          const std::map<std::string, OrderState>& managed_orders,
                                          std::string_view instrument_name = {});

using EffectiveBboView = EffectiveBbo;
[[nodiscard]] inline std::optional<BookLevel> effective_best_bid(
    const OrderBook& book, std::span<const OrderState> managed_orders,
    std::string_view instrument_name = {}) {
    return effective_bbo(book, managed_orders, instrument_name).bid;
}
[[nodiscard]] inline std::optional<BookLevel> effective_best_ask(
    const OrderBook& book, std::span<const OrderState> managed_orders,
    std::string_view instrument_name = {}) {
    return effective_bbo(book, managed_orders, instrument_name).ask;
}

[[nodiscard]] inline std::optional<BookLevel> effective_best_bid(
    const OrderBook& book, const std::map<std::string, OrderState>& managed_orders,
    std::string_view instrument_name = {}) {
    return effective_bbo(book, managed_orders, instrument_name).bid;
}
[[nodiscard]] inline std::optional<BookLevel> effective_best_ask(
    const OrderBook& book, const std::map<std::string, OrderState>& managed_orders,
    std::string_view instrument_name = {}) {
    return effective_bbo(book, managed_orders, instrument_name).ask;
}

struct PositionState {
    std::string instrument_name;
    QuantityUsd amount_usd{0.0}; // Deribit futures amounts are USD units.
    PriceUsd average_price_usd{0.0};
    PriceUsd mark_price_usd{0.0};
};

struct AccountState {
    QuantityBtc equity_btc{0.0};
    double equity_usd{0.0};
    QuantityBtc available_equity_btc{0.0};
    double available_equity_usd{0.0};
};

struct TradingState {
    AccountState account;
    std::map<std::string, PositionState> positions;
    std::map<std::string, OrderState> orders;
};

struct VolatilitySample {
    double log_return_fraction{0.0};
    TimePoint sample_time{};
};
using TimestampedReturn = VolatilitySample;
using ReturnSample = VolatilitySample;


class RollingReturnVolatility {
public:
    explicit RollingReturnVolatility(std::size_t capacity,
                                     double return_cap_fraction = 0.20,
                                     double variance_cap_fraction = 1.0,
                                     double ewma_weight = 1.0);

    bool add_return(double log_return_fraction);
    bool add_return(double log_return_fraction, TimePoint sample_time);
    bool add_return(TimePoint sample_time, double log_return_fraction) {
        return add_return(log_return_fraction, sample_time);
    }
    bool add_sample(double log_return_fraction, TimePoint sample_time) {
        return add_return(log_return_fraction, sample_time);
    }
    bool add_sample(TimePoint sample_time, double log_return_fraction) {
        return add_return(log_return_fraction, sample_time);
    }
    bool add_observation(PriceUsd mid_price, TimePoint sample_time);
    void clear() noexcept;
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] std::size_t capacity() const noexcept { return values_.size(); }
    [[nodiscard]] double variance() const noexcept;
    [[nodiscard]] double volatility() const noexcept;
    [[nodiscard]] double annualized_variance() const noexcept;
    [[nodiscard]] double annualized_volatility() const noexcept;
    [[nodiscard]] double volatility_annualized() const noexcept {
        return annualized_volatility();
    }
    [[nodiscard]] double ewma_weight() const noexcept { return ewma_weight_; }
    [[nodiscard]] bool full() const noexcept { return size_ == values_.size(); }

private:
    std::vector<double> values_;
    std::vector<TimePoint> timestamps_;
    std::size_t next_{0};
    std::size_t size_{0};
    double return_cap_fraction_{0.20};
    double variance_cap_fraction_{1.0};
    double ewma_weight_{1.0};
    bool timestamped_{false};
    PriceUsd previous_price_{0.0};
    TimePoint previous_time_{};
};
using RollingVolatilityEstimator = RollingReturnVolatility;
using TimestampVolatilityEstimator = RollingReturnVolatility;
using AnnualizedVolatilityEstimator = RollingReturnVolatility;

[[nodiscard]] double annualized_variance(std::span<const VolatilitySample> samples,
                                          double return_cap_fraction = 0.20,
                                          double variance_cap_fraction = 1.0,
                                          double ewma_weight = 1.0) noexcept;
[[nodiscard]] double annualized_volatility(std::span<const VolatilitySample> samples,
                                           double return_cap_fraction = 0.20,
                                           double variance_cap_fraction = 1.0,
                                           double ewma_weight = 1.0) noexcept;
[[nodiscard]] inline double annualized_volatility(
    const std::vector<VolatilitySample>& samples, double return_cap_fraction = 0.20,
    double variance_cap_fraction = 1.0, double ewma_weight = 1.0) noexcept {
    return annualized_volatility(std::span<const VolatilitySample>(samples), return_cap_fraction,
                                 variance_cap_fraction, ewma_weight);
}

struct InventoryLimitConfig {
    QuantityBtc long_limit_fraction{1.0};
    QuantityBtc short_limit_fraction{2.0};
    double decay_per_day{0.1};
};

struct InventoryLimits {
    QuantityBtc bid_capacity_btc{0.0};
    QuantityBtc ask_capacity_btc{0.0};
};

InventoryLimits expiry_decayed_inventory_limits(
    QuantityBtc account_equity_btc, QuantityUsd position_amount_usd,
    PriceUsd reference_price_usd, const InventoryLimitConfig& config,
    TimePoint expiration, TimePoint now);

[[nodiscard]] double tick_size_floor(PriceUsd price_usd, PriceUsd tick_size_usd) noexcept;
[[nodiscard]] double tick_size_ceil(PriceUsd price_usd, PriceUsd tick_size_usd) noexcept;
// Spellings used by the original strategy.
[[nodiscard]] inline double ticksize_floor(PriceUsd p, PriceUsd t) noexcept {
    return tick_size_floor(p, t);
}
[[nodiscard]] inline double ticksize_ceil(PriceUsd p, PriceUsd t) noexcept {
    return tick_size_ceil(p, t);
}

} // namespace deribit
