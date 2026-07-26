#include "deribit/strategy.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
namespace deribit {
namespace {
constexpr std::size_t kHardMaximumLayers = 5;
}

BollingerState::BollingerState(std::size_t window)
    : window_(std::clamp(window, std::size_t{1}, kMaximumWindow)) {}

bool BollingerState::add(double value) noexcept {
    if (!std::isfinite(value)) {
        return false;
    }
    values_[next_] = value;
    next_ = (next_ + 1) % window_;
    count_ = std::min(count_ + 1, window_);
    return true;
}

void BollingerState::clear() noexcept {
    values_.fill(0.0);
    next_ = 0;
    count_ = 0;
}

double BollingerState::mean() const noexcept {
    if (count_ == 0) {
        return 0.0;
    }
    long double sum = 0.0L;
    for (std::size_t index = 0; index < count_; ++index) {
        sum += values_[index];
    }
    return static_cast<double>(sum / static_cast<long double>(count_));
}

double BollingerState::deviation() const noexcept {
    if (count_ == 0) {
        return 0.0;
    }
    const auto center = mean();
    long double sum_squares = 0.0L;
    for (std::size_t index = 0; index < count_; ++index) {
        const auto delta = static_cast<long double>(values_[index]) - center;
        sum_squares += delta * delta;
    }
    return std::sqrt(static_cast<double>(sum_squares / static_cast<long double>(count_)));
}

double BollingerState::lower_band() const noexcept {
    return mean() - 2.0 * deviation();
}

double BollingerState::upper_band() const noexcept {
    return mean() + 2.0 * deviation();
}

BollingerDecision BollingerGate::evaluate(double divided) const noexcept {
    if (!std::isfinite(divided) || divided < 0.0) {
        return BollingerDecision::HardCancel;
    }
    if (divided >= kHardCancelThreshold) {
        return BollingerDecision::HardCancel;
    }
    if (divided >= kNoTradeThreshold) {
        return BollingerDecision::NoTrade;
    }
    return BollingerDecision::Quote;
}

BollingerDecision BollingerGate::update(double value) noexcept {
    if (!state_.add(value) || !state_.ready()) {
        decision_ = BollingerDecision::Warmup;
        return decision_;
    }
    const auto lower = state_.lower_band();
    const auto upper = state_.upper_band();
    if (!std::isfinite(lower) || !std::isfinite(upper) || lower <= 0.0 ||
        upper < lower) {
        decision_ = BollingerDecision::HardCancel;
        return decision_;
    }
    const auto divided = (upper / lower - 1.0) * 100.0;
    if (!std::isfinite(divided)) {
        decision_ = BollingerDecision::HardCancel;
        return decision_;
    }
    decision_ = evaluate(divided);
    return decision_;
}

void BollingerGate::clear() noexcept {
    state_.clear();
    decision_ = BollingerDecision::Warmup;
}

namespace {

bool finite_positive(double value) noexcept {
    return std::isfinite(value) && value > 0.0;
}

bool valid_book_level(const BookLevel& level) noexcept {
    return finite_positive(level.price_usd) && std::isfinite(level.amount_usd) &&
           level.amount_usd > 0.0;
}

bool valid_input(const QuotePlanningInput& input, const QuotePlannerConfig& config,
                 BookLevel& best_bid, BookLevel& best_ask) {
    if (input.instrument == nullptr || input.monitor_mode ||
        (input.book == nullptr && input.effective_bbo == nullptr) ||
        !input.instrument->valid() || !input.instrument->active ||
        input.instrument->expired(input.now) || input.universe_size == 0 ||
        !std::isfinite(input.account_equity_btc) || input.account_equity_btc <= 0.0 ||
        !std::isfinite(input.position_amount_usd) ||
        !finite_positive(input.reference_price_usd) ||
        !std::isfinite(input.volatility_fraction) || input.volatility_fraction < 0.0 ||
        !std::isfinite(input.anchor_volatility_fraction) ||
        input.anchor_volatility_fraction < 0.0 ||
        !std::isfinite(config.market_impact_fraction) ||
        config.market_impact_fraction < 0.0 ||
        !std::isfinite(config.risk_charge_per_vol_fraction) ||
        config.risk_charge_per_vol_fraction < 0.0 ||
        !std::isfinite(config.order_fraction_of_equity_btc) ||
        config.order_fraction_of_equity_btc <= 0.0 ||
        !finite_positive(config.minimum_order_usd)) {
        return false;
    }
    const auto bollinger_decision =
        input.bollinger_gate != nullptr ? input.bollinger_gate->decision()
                                        : input.bollinger_decision;
    if (bollinger_decision != BollingerDecision::Disabled &&
        bollinger_decision != BollingerDecision::Quote) {
        return false;
    }
    std::optional<BookLevel> bid;
    std::optional<BookLevel> ask;
    if (input.effective_bbo != nullptr) {
        bid = input.effective_bbo->bid;
        ask = input.effective_bbo->ask;
    } else if (input.book != nullptr) {
        bid = input.book->best_bid();
        ask = input.book->best_ask();
    }
    if (!bid || !ask || !valid_book_level(*bid) || !valid_book_level(*ask) ||
        bid->price_usd >= ask->price_usd) {
        return false;
    }
    best_bid = *bid;
    best_ask = *ask;
    return true;
}

bool spread_bbo(const QuotePlanningInput& input, BookLevel& best_bid,
                BookLevel& best_ask) {
    if (input.instrument == nullptr ||
        (input.book == nullptr && input.effective_bbo == nullptr) ||
        !input.instrument->valid() || !input.instrument->active ||
        input.instrument->expired(input.now) || !finite_positive(input.reference_price_usd) ||
        !std::isfinite(input.instrument->min_trade_amount_usd) ||
        input.instrument->min_trade_amount_usd < 0.0 ||
        !std::isfinite(input.instrument->lot_size_usd) ||
        input.instrument->lot_size_usd < 0.0) {
        return false;
    }

    std::optional<BookLevel> bid;
    std::optional<BookLevel> ask;
    if (input.effective_bbo != nullptr) {
        bid = input.effective_bbo->bid;
        ask = input.effective_bbo->ask;
    } else {
        bid = input.book->best_bid();
        ask = input.book->best_ask();
    }
    if (!bid || !ask || !valid_book_level(*bid) || !valid_book_level(*ask) ||
        bid->price_usd >= ask->price_usd) {
        return false;
    }
    best_bid = *bid;
    best_ask = *ask;
    return true;
}

double amount_step(const InstrumentMetadata& instrument) noexcept {
    auto step = 0.0;
    if (finite_positive(instrument.contract_size_usd)) {
        step = instrument.contract_size_usd;
    }
    if (finite_positive(instrument.lot_size_usd)) {
        step = std::max(step, instrument.lot_size_usd);
    }
    return step;
}

double amount_floor(double amount_usd, double step_usd) noexcept {
    if (!finite_positive(amount_usd)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    if (!finite_positive(step_usd)) {
        return amount_usd;
    }
    const auto lots = std::floor(static_cast<long double>(amount_usd) /
                                 static_cast<long double>(step_usd));
    return static_cast<double>(lots * static_cast<long double>(step_usd));
}

} // namespace

QuotePlanner::QuotePlanner(QuotePlannerConfig config) : config_(std::move(config)) {}

QuotePlan QuotePlanner::plan(const QuotePlanningInput& input) const {
    QuotePlan result;
    BookLevel best_bid;
    BookLevel best_ask;
    const auto layers = std::min({config_.requested_layers, config_.max_layers,
                                  kHardMaximumLayers});
    if (layers == 0 || !valid_input(input, config_, best_bid, best_ask)) {
        return result;
    }

    const auto limits = expiry_decayed_inventory_limits(
        input.account_equity_btc, input.position_amount_usd, input.reference_price_usd,
        config_.inventory, input.instrument->expiration, input.now);
    const auto universe_size = static_cast<double>(input.universe_size);
    const auto bid_capacity_btc = limits.bid_capacity_btc / universe_size;
    const auto ask_capacity_btc = limits.ask_capacity_btc / universe_size;
    const auto order_amount_btc = std::max(
        config_.order_fraction_of_equity_btc * input.account_equity_btc / universe_size,
        config_.minimum_order_usd / input.reference_price_usd);
    if (!finite_positive(order_amount_btc) || !std::isfinite(bid_capacity_btc) ||
        !std::isfinite(ask_capacity_btc)) {
        return result;
    }
    const auto layers_for_capacity = [order_amount_btc](double capacity) {
        if (!std::isfinite(capacity) || capacity <= 0.0) {
            return std::size_t{0};
        }
        const auto count = std::floor(capacity / order_amount_btc);
        return count >= static_cast<double>(std::numeric_limits<std::size_t>::max())
                   ? std::numeric_limits<std::size_t>::max()
                   : static_cast<std::size_t>(count);
    };
    const auto bid_layers =
        std::min(layers, layers_for_capacity(bid_capacity_btc));
    const auto ask_layers =
        std::min(layers, layers_for_capacity(ask_capacity_btc));
    if (bid_layers == 0 && ask_layers == 0) {
        return result;
    }

    const auto effective_volatility =
        std::max(input.volatility_fraction, input.anchor_volatility_fraction);
    const auto one_sided_risk = config_.risk_charge_per_vol_fraction *
                                effective_volatility;
    if (!std::isfinite(one_sided_risk) || one_sided_risk > 700.0) {
        return result;
    }
    const auto risk_factor = std::exp(one_sided_risk);

    const auto bid_base = input.reference_price_usd *
                          std::exp(-config_.market_impact_fraction) / risk_factor;
    const auto ask_base = input.reference_price_usd *
                          std::exp(config_.market_impact_fraction) * risk_factor;
    if (!finite_positive(bid_base) || !finite_positive(ask_base)) {
        return result;
    }

    result.bids.reserve(bid_layers);
    result.asks.reserve(ask_layers);
    const auto tick = input.instrument->tick_size_usd;
    for (std::size_t index = 0; index < bid_layers; ++index) {
        const auto raw = bid_base / std::pow(risk_factor, static_cast<double>(index));
        auto price = tick_size_floor(raw, tick);
        if (index != 0) {
            price = tick_size_floor(std::min(price, result.bids.back().price_usd - tick), tick);
        }
        if (!finite_positive(price) || price >= best_ask.price_usd ||
            (index != 0 && price >= result.bids.back().price_usd)) {
            result.clear();
            return result;
        }
        result.bids.push_back({OrderSide::Buy, price, order_amount_btc * input.reference_price_usd,
                               true});
    }
    for (std::size_t index = 0; index < ask_layers; ++index) {
        const auto raw = ask_base * std::pow(risk_factor, static_cast<double>(index));
        auto price = tick_size_ceil(raw, tick);
        if (index != 0) {
            price = tick_size_ceil(std::max(price, result.asks.back().price_usd + tick), tick);
        }
        if (!finite_positive(price) || price <= best_bid.price_usd ||
            (index != 0 && price <= result.asks.back().price_usd)) {
            result.clear();
            return result;
        }
        result.asks.push_back({OrderSide::Sell, price, order_amount_btc * input.reference_price_usd,
                               true});
    }

    // A reference price outside the market can otherwise make the two quote sides cross.
    if (!result.bids.empty() && !result.asks.empty() &&
        result.bids.front().price_usd >= result.asks.front().price_usd) {
        result.clear();
    }
    return result;
}

QuotePlan make_quote_plan(const QuotePlanningInput& input, const QuotePlannerConfig& config) {
    return QuotePlanner(config).plan(input);
}

std::optional<SpreadQuotePlan> make_spread_quote_plan(
    const QuotePlanningInput& dated, const QuotePlanningInput& perp,
    double minimum_basis_fraction, double max_delta_mismatch_btc) {
    if (!std::isfinite(minimum_basis_fraction) || minimum_basis_fraction < 0.0 ||
        !std::isfinite(max_delta_mismatch_btc) || max_delta_mismatch_btc < 0.0 ||
        dated.instrument == nullptr || perp.instrument == nullptr ||
        dated.instrument->kind != InstrumentKind::Future ||
        perp.instrument->kind != InstrumentKind::Future) {
        return std::nullopt;
    }

    BookLevel dated_bid;
    BookLevel dated_ask;
    BookLevel perp_bid;
    BookLevel perp_ask;
    if (!spread_bbo(dated, dated_bid, dated_ask) ||
        !spread_bbo(perp, perp_bid, perp_ask)) {
        return std::nullopt;
    }

    const auto dated_tick = dated.instrument->tick_size_usd;
    const auto perp_tick = perp.instrument->tick_size_usd;
    const auto dated_passive_floor = dated_ask.price_usd + dated_tick;
    const auto perp_passive_ceiling = perp_bid.price_usd - perp_tick;
    const auto dated_sell_price =
        tick_size_ceil(dated_passive_floor, dated_tick);
    const auto perp_buy_price =
        tick_size_floor(perp_passive_ceiling, perp_tick);

    if (!finite_positive(dated_sell_price) || !finite_positive(perp_buy_price) ||
        !finite_positive(dated_passive_floor) ||
        !finite_positive(perp_passive_ceiling) ||
        dated_sell_price < dated_passive_floor ||
        dated_sell_price <= dated_bid.price_usd ||
        perp_buy_price > perp_passive_ceiling ||
        perp_buy_price >= perp_ask.price_usd) {
        return std::nullopt;
    }

    const auto quoted_basis =
        (dated_sell_price - perp_buy_price) / perp_buy_price;
    if (!std::isfinite(quoted_basis) ||
        quoted_basis < minimum_basis_fraction) {
        return std::nullopt;
    }

    const auto dated_available_btc = dated_ask.amount_usd / dated.reference_price_usd;
    const auto perp_available_btc = perp_bid.amount_usd / perp.reference_price_usd;
    const auto target_btc = std::min(dated_available_btc, perp_available_btc);
    if (!finite_positive(target_btc)) {
        return std::nullopt;
    }

    const auto dated_amount = amount_floor(
        target_btc * dated.reference_price_usd, amount_step(*dated.instrument));
    const auto perp_amount = amount_floor(
        target_btc * perp.reference_price_usd, amount_step(*perp.instrument));
    if (!finite_positive(dated_amount) || !finite_positive(perp_amount) ||
        (dated.instrument->min_trade_amount_usd > 0.0 &&
         dated_amount < dated.instrument->min_trade_amount_usd) ||
        (perp.instrument->min_trade_amount_usd > 0.0 &&
         perp_amount < perp.instrument->min_trade_amount_usd)) {
        return std::nullopt;
    }

    const auto dated_btc = dated_amount / dated.reference_price_usd;
    const auto perp_btc = perp_amount / perp.reference_price_usd;
    const auto mismatch = std::abs(dated_btc - perp_btc);
    if (!std::isfinite(mismatch) || mismatch > max_delta_mismatch_btc) {
        return std::nullopt;
    }

    SpreadQuotePlan result;
    result.dated.order = {OrderSide::Sell, dated_sell_price, dated_amount, true};
    result.dated.amount_btc = dated_btc;
    result.perp.order = {OrderSide::Buy, perp_buy_price, perp_amount, true};
    result.perp.amount_btc = perp_btc;
    result.basis_fraction = quoted_basis;
    result.delta_mismatch_btc = mismatch;
    return result;
}

} // namespace deribit
