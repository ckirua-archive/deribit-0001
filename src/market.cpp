#include "deribit/market.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace deribit {
namespace {

constexpr double kEpsilon = 1.0e-12;

bool finite_positive(double value) noexcept {
    return std::isfinite(value) && value > 0.0;
}

bool same_price(double lhs, double rhs) noexcept {
    return std::abs(lhs - rhs) <= kEpsilon * std::max({1.0, std::abs(lhs), std::abs(rhs)});
}

} // namespace

bool OrderBook::valid_level(const BookLevel& level) noexcept {
    return finite_positive(level.price_usd) &&
           std::isfinite(level.amount_usd) && level.amount_usd > 0.0;
}

void OrderBook::sort_levels(std::vector<BookLevel>& levels, BookSide side) {
    std::sort(levels.begin(), levels.end(), [side](const BookLevel& lhs, const BookLevel& rhs) {
        if (lhs.price_usd == rhs.price_usd) {
            return lhs.amount_usd < rhs.amount_usd;
        }
        return side == BookSide::Bid ? lhs.price_usd > rhs.price_usd
                                     : lhs.price_usd < rhs.price_usd;
    });
}

bool OrderBook::apply_level(std::vector<BookLevel>& levels, const BookLevel& change,
                            BookSide side) {
    const auto it = std::find_if(levels.begin(), levels.end(), [&change](const BookLevel& level) {
        return same_price(level.price_usd, change.price_usd);
    });
    if (change.amount_usd == 0.0) {
        if (it != levels.end()) {
            levels.erase(it);
        }
        return true;
    }
    if (!valid_level(change)) {
        return false;
    }
    if (it == levels.end()) {
        levels.push_back(change);
    } else {
        *it = change;
    }
    sort_levels(levels, side);
    return true;
}

bool OrderBook::apply_snapshot(const BookSnapshot& snapshot) {
    if (snapshot.change_id == 0) {
        return false;
    }
    auto bids = snapshot.bids;
    auto asks = snapshot.asks;
    for (const auto& level : bids) {
        if (!valid_level(level)) {
            return false;
        }
    }
    for (const auto& level : asks) {
        if (!valid_level(level)) {
            return false;
        }
    }
    sort_levels(bids, BookSide::Bid);
    sort_levels(asks, BookSide::Ask);
    const auto duplicate = [](const std::vector<BookLevel>& levels) {
        return std::adjacent_find(levels.begin(), levels.end(), [](const BookLevel& lhs,
                                                                   const BookLevel& rhs) {
                   return same_price(lhs.price_usd, rhs.price_usd);
               }) != levels.end();
    };
    if (duplicate(bids) || duplicate(asks)) {
        return false;
    }
    if (!bids.empty() && !asks.empty() && bids.front().price_usd >= asks.front().price_usd) {
        return false;
    }
    bids_ = std::move(bids);
    asks_ = std::move(asks);
    change_id_ = snapshot.change_id;
    synchronized_ = true;
    return true;
}

bool OrderBook::apply_change(const BookChange& change) {
    if (!synchronized_ || change.change_id == 0 ||
        change.prev_change_id != change_id_ || change.change_id <= change.prev_change_id) {
        synchronized_ = false;
        return false;
    }
    auto bids = bids_;
    auto asks = asks_;
    for (const auto& level_change : change.changes) {
        if (!finite_positive(level_change.price_usd) ||
            !std::isfinite(level_change.amount_usd) || level_change.amount_usd < 0.0) {
            synchronized_ = false;
            return false;
        }
        BookLevel level{level_change.price_usd, level_change.amount_usd};
        if (!apply_level(level_change.side == BookSide::Bid ? bids : asks, level,
                         level_change.side)) {
            synchronized_ = false;
            return false;
        }
    }
    if (!bids.empty() && !asks.empty() && bids.front().price_usd >= asks.front().price_usd) {
        synchronized_ = false;
        return false;
    }
    bids_ = std::move(bids);
    asks_ = std::move(asks);
    change_id_ = change.change_id;
    return true;
}

void OrderBook::clear() noexcept {
    bids_.clear();
    asks_.clear();
    change_id_ = 0;
    synchronized_ = false;
}

std::optional<BookLevel> OrderBook::best_bid() const {
    if (bids_.empty()) {
        return std::nullopt;
    }
    return bids_.front();
}

std::optional<BookLevel> OrderBook::best_ask() const {
    if (asks_.empty()) {
        return std::nullopt;
    }
    return asks_.front();
}

EffectiveBbo effective_bbo(const OrderBook& book, std::span<const OrderState> managed_orders,
                           std::string_view instrument_name) {
    EffectiveBbo result;
    if (!book.synchronized()) {
        return result;
    }
    const auto external_level = [&](const BookLevel& level, BookSide side)
        -> std::optional<BookLevel> {
        if (!finite_positive(level.price_usd) || !std::isfinite(level.amount_usd) ||
            level.amount_usd <= 0.0) {
            return std::nullopt;
        }
        long double managed_amount = 0.0L;
        for (const auto& order : managed_orders) {
            if (order.status != OrderStatus::Open &&
                order.status != OrderStatus::PartiallyFilled) {
                continue;
            }
            if (!instrument_name.empty() && order.instrument_name != instrument_name) {
                continue;
            }
            const auto order_side = order.side == OrderSide::Buy ? BookSide::Bid : BookSide::Ask;
            if (order_side != side || !same_price(order.price_usd, level.price_usd) ||
                !std::isfinite(order.amount_usd) || order.amount_usd <= 0.0 ||
                !std::isfinite(order.filled_amount_usd) || order.filled_amount_usd < 0.0) {
                continue;
            }
            managed_amount += std::max(0.0, order.amount_usd - order.filled_amount_usd);
        }
        const auto remaining = static_cast<long double>(level.amount_usd) - managed_amount;
        if (!(remaining > 0.0L) || !std::isfinite(static_cast<double>(remaining))) {
            return std::nullopt;
        }
        return BookLevel{level.price_usd, static_cast<double>(remaining)};
    };
    for (const auto& level : book.bids()) {
        if ((result.bid = external_level(level, BookSide::Bid))) {
            break;
        }
    }
    for (const auto& level : book.asks()) {
        if ((result.ask = external_level(level, BookSide::Ask))) {
            break;
        }
    }
    return result;
}

EffectiveBbo effective_bbo(const OrderBook& book,
                           const std::map<std::string, OrderState>& managed_orders,
                           std::string_view instrument_name) {
    EffectiveBbo result;
    if (!book.synchronized()) {
        return result;
    }
    const auto external_level = [&](const BookLevel& level, BookSide side)
        -> std::optional<BookLevel> {
        if (!finite_positive(level.price_usd) || !std::isfinite(level.amount_usd) ||
            level.amount_usd <= 0.0) {
            return std::nullopt;
        }
        long double managed_amount = 0.0L;
        for (const auto& [id, order] : managed_orders) {
            (void)id;
            if (order.status != OrderStatus::Open &&
                order.status != OrderStatus::PartiallyFilled) {
                continue;
            }
            if (!instrument_name.empty() && order.instrument_name != instrument_name) {
                continue;
            }
            const auto order_side = order.side == OrderSide::Buy ? BookSide::Bid : BookSide::Ask;
            if (order_side != side || !same_price(order.price_usd, level.price_usd) ||
                !std::isfinite(order.amount_usd) || order.amount_usd <= 0.0 ||
                !std::isfinite(order.filled_amount_usd) || order.filled_amount_usd < 0.0) {
                continue;
            }
            managed_amount += std::max(0.0, order.amount_usd - order.filled_amount_usd);
        }
        const auto remaining = static_cast<long double>(level.amount_usd) - managed_amount;
        if (!(remaining > 0.0L) || !std::isfinite(static_cast<double>(remaining))) {
            return std::nullopt;
        }
        return BookLevel{level.price_usd, static_cast<double>(remaining)};
    };
    for (const auto& level : book.bids()) {
        if ((result.bid = external_level(level, BookSide::Bid))) break;
    }
    for (const auto& level : book.asks()) {
        if ((result.ask = external_level(level, BookSide::Ask))) break;
    }
    return result;
}

bool InstrumentMetadata::valid() const noexcept {
    if (instrument_name.empty() || !finite_positive(tick_size_usd) ||
        kind == InstrumentKind::Unknown) {
        return false;
    }
    return kind != InstrumentKind::Future || finite_positive(contract_size_usd);
}

bool InstrumentMetadata::expired(TimePoint now) const noexcept {
    return expiration != TimePoint{} && now >= expiration;
}

RollingReturnVolatility::RollingReturnVolatility(std::size_t capacity,
                                                 double return_cap_fraction,
                                                 double variance_cap_fraction,
                                                 double ewma_weight)
    : values_(capacity),
      timestamps_(capacity),
      return_cap_fraction_(std::isfinite(return_cap_fraction)
                               ? std::abs(return_cap_fraction)
                               : 0.20),
      variance_cap_fraction_(std::isfinite(variance_cap_fraction)
                                 ? std::max(0.0, variance_cap_fraction)
                                 : 1.0),
      ewma_weight_(std::isfinite(ewma_weight)
                       ? std::clamp(ewma_weight, 0.0, 1.0)
                       : 1.0) {}

bool RollingReturnVolatility::add_return(double log_return_fraction) {
    if (values_.empty() || !std::isfinite(log_return_fraction)) {
        return false;
    }
    const auto clipped = std::clamp(log_return_fraction, -return_cap_fraction_,
                                    return_cap_fraction_);
    values_[next_] = clipped;
    timestamps_[next_] = TimePoint{};
    next_ = (next_ + 1) % values_.size();
    size_ = std::min(size_ + 1, values_.size());
    timestamped_ = false;
    return true;
}

bool RollingReturnVolatility::add_return(double log_return_fraction, TimePoint sample_time) {
    if (values_.empty() || !std::isfinite(log_return_fraction) ||
        sample_time == TimePoint{} || (timestamped_ && size_ != 0 && sample_time <= previous_time_)) {
        return false;
    }
    const auto clipped = std::clamp(log_return_fraction, -return_cap_fraction_,
                                    return_cap_fraction_);
    values_[next_] = clipped;
    timestamps_[next_] = sample_time;
    next_ = (next_ + 1) % values_.size();
    size_ = std::min(size_ + 1, values_.size());
    timestamped_ = true;
    previous_time_ = sample_time;
    return true;
}

bool RollingReturnVolatility::add_observation(PriceUsd mid_price, TimePoint sample_time) {
    if (!finite_positive(mid_price) || sample_time == TimePoint{} ||
        (previous_time_ != TimePoint{} && sample_time <= previous_time_)) {
        return false;
    }
    if (previous_time_ == TimePoint{}) {
        previous_price_ = mid_price;
        previous_time_ = sample_time;
        return true;
    }
    const auto log_return = std::log(mid_price / previous_price_);
    if (!std::isfinite(log_return) || !add_return(log_return, sample_time)) {
        return false;
    }
    previous_price_ = mid_price;
    return true;
}

void RollingReturnVolatility::clear() noexcept {
    std::fill(values_.begin(), values_.end(), 0.0);
    std::fill(timestamps_.begin(), timestamps_.end(), TimePoint{});
    next_ = 0;
    size_ = 0;
    timestamped_ = false;
    previous_price_ = 0.0;
    previous_time_ = TimePoint{};
}

double RollingReturnVolatility::variance() const noexcept {
    if (size_ == 0) {
        return 0.0;
    }
    long double sum_squares = 0.0L;
    for (std::size_t index = 0; index < size_; ++index) {
        const auto value = values_[index];
        sum_squares += static_cast<long double>(value) * value;
    }
    const auto result = static_cast<double>(sum_squares / static_cast<long double>(size_));
    return std::min(result, variance_cap_fraction_);
}

double RollingReturnVolatility::volatility() const noexcept {
    return std::sqrt(variance());
}

double RollingReturnVolatility::annualized_variance() const noexcept {
    if (!timestamped_ || size_ < 2 || values_.empty()) {
        return 0.0;
    }
    constexpr long double kSecondsPerYear = 365.0L * 24.0L * 60.0L * 60.0L;
    long double weighted = 0.0L;
    bool initialized = false;
    std::size_t observations = 0;
    const auto first = size_ == values_.size() ? next_ : 0;
    TimePoint previous = timestamps_[first];
    if (previous == TimePoint{}) {
        return 0.0;
    }
    for (std::size_t offset = 1; offset < size_; ++offset) {
        const auto index = (first + offset) % values_.size();
        const auto timestamp = timestamps_[index];
        if (timestamp <= previous || timestamp == TimePoint{}) {
            return 0.0;
        }
        const auto seconds = std::chrono::duration<long double>(timestamp - previous).count();
        if (!(seconds > 0.0L) || !std::isfinite(static_cast<double>(seconds))) {
            return 0.0;
        }
        const auto years = seconds / kSecondsPerYear;
        const auto annualized = static_cast<long double>(values_[index]) *
                                values_[index] / years;
        if (!std::isfinite(static_cast<double>(annualized))) {
            return 0.0;
        }
        if (!initialized) {
            weighted = annualized;
            initialized = true;
        } else {
            weighted = static_cast<long double>(ewma_weight_) * annualized +
                       static_cast<long double>(1.0 - ewma_weight_) * weighted;
        }
        ++observations;
        previous = timestamp;
    }
    if (observations == 0) {
        return 0.0;
    }
    const auto result = static_cast<double>(weighted);
    return std::min(result, variance_cap_fraction_);
}

double RollingReturnVolatility::annualized_volatility() const noexcept {
    return std::sqrt(annualized_variance());
}


double annualized_variance(std::span<const VolatilitySample> samples,
                            double return_cap_fraction, double variance_cap_fraction,
                            double ewma_weight) noexcept {
    constexpr std::size_t kMaximumSamples = 4096;
    constexpr long double kSecondsPerYear = 365.0L * 24.0L * 60.0L * 60.0L;
    if (samples.size() < 2 || samples.size() > kMaximumSamples ||
        !std::isfinite(return_cap_fraction) || !std::isfinite(variance_cap_fraction) ||
        !std::isfinite(ewma_weight) || variance_cap_fraction < 0.0) {
        return 0.0;
    }
    const auto return_cap = std::abs(return_cap_fraction);
    const auto weight = std::clamp(ewma_weight, 0.0, 1.0);
    long double weighted = 0.0L;
    bool initialized = false;
    for (std::size_t index = 1; index < samples.size(); ++index) {
        const auto& prior = samples[index - 1];
        const auto& sample = samples[index];
        if (prior.sample_time == TimePoint{} || sample.sample_time <= prior.sample_time ||
            !std::isfinite(prior.log_return_fraction) ||
            !std::isfinite(sample.log_return_fraction)) {
            return 0.0;
        }
        const auto seconds =
            std::chrono::duration<long double>(sample.sample_time - prior.sample_time).count();
        if (!(seconds > 0.0L) || !std::isfinite(static_cast<double>(seconds))) {
            return 0.0;
        }
        const auto clipped =
            std::clamp(sample.log_return_fraction, -return_cap, return_cap);
        const auto years = seconds / kSecondsPerYear;
        const auto value = static_cast<long double>(clipped) * clipped / years;
        if (!std::isfinite(static_cast<double>(value))) {
            return 0.0;
        }
        weighted = initialized ? static_cast<long double>(weight) * value +
                                    static_cast<long double>(1.0 - weight) * weighted
                              : value;
        initialized = true;
    }
    if (!initialized) {
        return 0.0;
    }
    return std::min(static_cast<double>(weighted), std::max(0.0, variance_cap_fraction));
}

double annualized_volatility(std::span<const VolatilitySample> samples,
                             double return_cap_fraction, double variance_cap_fraction,
                             double ewma_weight) noexcept {
    return std::sqrt(annualized_variance(samples, return_cap_fraction, variance_cap_fraction,
                                          ewma_weight));
}
InventoryLimits expiry_decayed_inventory_limits(
    QuantityBtc account_equity_btc, QuantityUsd position_amount_usd,
    PriceUsd reference_price_usd, const InventoryLimitConfig& config,
    TimePoint expiration, TimePoint now) {
    if (!std::isfinite(account_equity_btc) || account_equity_btc <= 0.0 ||
        !std::isfinite(position_amount_usd) || !std::isfinite(reference_price_usd) ||
        reference_price_usd <= 0.0 || !std::isfinite(config.long_limit_fraction) ||
        !std::isfinite(config.short_limit_fraction) || !std::isfinite(config.decay_per_day)) {
        return {};
    }
    const double days_to_expiry =
        expiration != TimePoint{} && expiration > now
            ? std::chrono::duration<double, std::ratio<86400>>(expiration - now).count()
            : 0.0;
    const double decay = expiration == TimePoint{}
                             ? 1.0
                             : std::max(0.0, std::min(1.0, config.decay_per_day)) == 0.0
                                   ? 0.0
                                   : 1.0 - std::exp(-std::max(0.0, config.decay_per_day) *
                                                    days_to_expiry);
    const double position_btc = position_amount_usd / reference_price_usd;
    const double long_limit = std::max(0.0, account_equity_btc *
                                                std::max(0.0, config.long_limit_fraction) *
                                                decay - position_btc);
    const double short_limit = std::max(0.0, account_equity_btc *
                                                 std::max(0.0, config.short_limit_fraction) *
                                                 decay + position_btc);
    return {long_limit, short_limit};
}

double tick_size_floor(PriceUsd price_usd, PriceUsd tick_size_usd) noexcept {
    if (!finite_positive(price_usd) || !finite_positive(tick_size_usd)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const auto ticks = std::floor(static_cast<long double>(price_usd) /
                                  static_cast<long double>(tick_size_usd) + 1.0e-12L);
    return static_cast<double>(ticks * static_cast<long double>(tick_size_usd));
}

double tick_size_ceil(PriceUsd price_usd, PriceUsd tick_size_usd) noexcept {
    if (!finite_positive(price_usd) || !finite_positive(tick_size_usd)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const auto ticks = std::ceil(static_cast<long double>(price_usd) /
                                 static_cast<long double>(tick_size_usd) - 1.0e-12L);
    return static_cast<double>(ticks * static_cast<long double>(tick_size_usd));
}

} // namespace deribit
