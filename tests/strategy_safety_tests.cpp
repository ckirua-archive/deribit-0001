#include "deribit/market.hpp"
#include "deribit/strategy.hpp"

#include <cassert>
#include <chrono>
#include <cmath>
#include <limits>
#include <vector>

namespace {
using namespace deribit;
using namespace std::chrono_literals;

void expect_near(double actual, double expected, double tolerance = 1.0e-12) {
    assert(std::isfinite(actual));
    assert(std::abs(actual - expected) <= tolerance);
}

void test_timestamped_annualized_volatility_weighting_and_caps() {
    const auto first_time = TimePoint{} + 1s;
    const std::vector<VolatilitySample> samples{
        {0.01, first_time},
        {0.02, first_time + 24h},
        {0.04, first_time + 72h},
    };

    constexpr double seconds_per_year = 365.0 * 24.0 * 60.0 * 60.0;
    const auto first_annualized = 0.02 * 0.02 * seconds_per_year / (24.0 * 60.0 * 60.0);
    const auto second_annualized = 0.04 * 0.04 * seconds_per_year / (48.0 * 60.0 * 60.0);
    const auto expected_weighted = 0.5 * second_annualized + 0.5 * first_annualized;

    expect_near(annualized_variance(samples, 0.20, 1.0, 0.5), expected_weighted);
    expect_near(annualized_volatility(samples, 0.20, 1.0, 0.5),
                std::sqrt(expected_weighted));

    // The second return is clipped to 0.03 before annualization; EWMA then weights it.
    const auto clipped_second = 0.03 * 0.03 * seconds_per_year / (48.0 * 60.0 * 60.0);
    const auto expected_clipped = 0.5 * clipped_second + 0.5 * first_annualized;
    expect_near(annualized_variance(samples, 0.03, 1.0, 0.5), expected_clipped);
    expect_near(annualized_variance(samples, 0.03, 0.12, 0.5), 0.12);

    RollingReturnVolatility rolling(3, 0.03, 1.0, 0.5);
    assert(rolling.add_return(samples[0].log_return_fraction, samples[0].sample_time));
    assert(rolling.add_return(samples[1].log_return_fraction, samples[1].sample_time));
    assert(rolling.add_return(samples[2].log_return_fraction, samples[2].sample_time));
    expect_near(rolling.annualized_variance(), expected_clipped);
}

void test_invalid_and_non_monotonic_samples_fail_closed() {
    const auto first_time = TimePoint{} + 1s;
    const auto valid = std::vector<VolatilitySample>{
        {0.01, first_time},
        {0.02, first_time + 1h},
    };
    assert(annualized_variance(valid) > 0.0);

    auto non_monotonic = valid;
    non_monotonic[1].sample_time = first_time;
    assert(annualized_variance(non_monotonic) == 0.0);

    auto invalid_timestamp = valid;
    invalid_timestamp[0].sample_time = TimePoint{};
    assert(annualized_variance(invalid_timestamp) == 0.0);

    auto invalid_return = valid;
    invalid_return[1].log_return_fraction = std::numeric_limits<double>::quiet_NaN();
    assert(annualized_variance(invalid_return) == 0.0);

    RollingReturnVolatility rolling(3);
    assert(rolling.add_return(0.01, first_time));
    assert(rolling.add_return(0.02, first_time + 1h));
    assert(rolling.size() == 2);
    assert(!rolling.add_return(0.03, first_time + 1h));
    assert(rolling.size() == 2);
    assert(!rolling.add_return(std::numeric_limits<double>::infinity(), first_time + 2h));
    assert(rolling.size() == 2);
}

void test_effective_bbo_subtracts_only_matching_managed_orders() {
    OrderBook book;
    assert(book.apply_snapshot(BookSnapshot{
        1, {{100.0, 10.0}, {99.0, 4.0}}, {{101.0, 8.0}, {102.0, 5.0}}}));

    const std::vector<OrderState> managed_orders{
        {"bid-open", "BTC-PERPETUAL", OrderSide::Buy, 100.0, 6.0, 1.0, true,
         OrderStatus::Open},
        {"bid-partial", "BTC-PERPETUAL", OrderSide::Buy, 100.0, 4.0, 1.0, true,
         OrderStatus::PartiallyFilled},
        {"ask-partial", "BTC-PERPETUAL", OrderSide::Sell, 101.0, 3.0, 1.0, true,
         OrderStatus::PartiallyFilled},
        // This order must not affect the requested instrument.
        {"other-instrument", "ETH-PERPETUAL", OrderSide::Buy, 100.0, 100.0, 0.0, true,
         OrderStatus::Open},
        // Terminal orders are not managed liquidity for this calculation.
        {"cancelled", "BTC-PERPETUAL", OrderSide::Sell, 101.0, 100.0, 0.0, true,
         OrderStatus::Cancelled},
    };

    const auto effective = effective_bbo(book, managed_orders, "BTC-PERPETUAL");
    assert(effective.bid.has_value());
    assert(effective.ask.has_value());
    expect_near(effective.bid->price_usd, 100.0);
    expect_near(effective.bid->amount_usd, 2.0);
    expect_near(effective.ask->price_usd, 101.0);
    expect_near(effective.ask->amount_usd, 6.0);

    OrderBook consumed_book;
    assert(consumed_book.apply_snapshot(BookSnapshot{2, {{100.0, 10.0}}, {{101.0, 8.0}}}));
    const std::vector<OrderState> consuming_orders{
        {"all-bid", "BTC-PERPETUAL", OrderSide::Buy, 100.0, 10.0, 4.0, true,
         OrderStatus::PartiallyFilled},
        {"rest-bid", "BTC-PERPETUAL", OrderSide::Buy, 100.0, 4.0, 0.0, true,
         OrderStatus::Open},
        {"all-ask", "BTC-PERPETUAL", OrderSide::Sell, 101.0, 8.0, 0.0, true,
         OrderStatus::Open},
    };
    const auto consumed = effective_bbo(consumed_book, consuming_orders, "BTC-PERPETUAL");
    assert(!consumed.bid.has_value());
    assert(!consumed.ask.has_value());
    assert(consumed.empty());
}

void test_bollinger_gate_thresholds_and_invalid_bands() {
    BollingerGate warmup(2);
    assert(warmup.update(100.0) == BollingerDecision::Warmup);
    assert(!warmup.state().ready());

    BollingerGate no_trade(2);
    assert(no_trade.update(100.0) == BollingerDecision::Warmup);
    // This pair yields a divided ratio of approximately 0.5006%, above 0.45%.
    assert(no_trade.update(100.25) == BollingerDecision::NoTrade);
    assert(no_trade.evaluate(0.45) == BollingerDecision::NoTrade);
    assert(no_trade.evaluate(0.450001) == BollingerDecision::NoTrade);

    BollingerGate hard_cancel(2);
    assert(hard_cancel.update(100.0) == BollingerDecision::Warmup);
    // This pair yields a divided ratio of approximately 0.6018%, above 0.55%.
    assert(hard_cancel.update(100.30) == BollingerDecision::HardCancel);
    assert(hard_cancel.evaluate(0.55) == BollingerDecision::HardCancel);
    assert(hard_cancel.evaluate(std::numeric_limits<double>::quiet_NaN()) ==
           BollingerDecision::HardCancel);

    BollingerGate invalid_band(2);
    assert(invalid_band.update(-1.0) == BollingerDecision::Warmup);
    assert(invalid_band.update(1.0) == BollingerDecision::HardCancel);
}

InstrumentMetadata valid_instrument(TimePoint expiration) {
    InstrumentMetadata instrument;
    instrument.instrument_name = "BTC-PERPETUAL";
    instrument.kind = InstrumentKind::Future;
    instrument.tick_size_usd = 0.5;
    instrument.contract_size_usd = 10.0;
    instrument.expiration = expiration;
    instrument.active = true;
    return instrument;
}

void test_planner_rejects_non_quote_and_accepts_effective_bbo() {
    const auto now = TimePoint{};
    auto instrument = valid_instrument(now + 24h);
    OrderBook book;
    // The raw ask is below the planner's quote; acceptance must therefore use
    // the effective BBO rather than the synchronized raw book.
    assert(book.apply_snapshot(BookSnapshot{1, {{99.0, 100.0}}, {{99.5, 100.0}}}));
    assert(book.synchronized());

    EffectiveBbo effective;
    effective.bid = BookLevel{99.0, 100.0};
    effective.ask = BookLevel{101.0, 100.0};

    QuotePlanningInput input;
    input.instrument = &instrument;
    input.book = &book;
    input.account_equity_btc = 10.0;
    input.effective_bbo = &effective;
    input.reference_price_usd = 100.0;
    input.now = now;
    input.monitor_mode = false;

    BollingerGate warmup_gate;
    input.bollinger_gate = &warmup_gate;
    const QuotePlanner planner;
    assert(planner.plan(input).empty());

    BollingerGate quote_gate(1);
    assert(quote_gate.update(100.0) == BollingerDecision::Quote);
    input.bollinger_gate = &quote_gate;
    const auto plan = planner.plan(input);
    assert(!plan.empty());
    assert(!plan.bids.empty());
    assert(!plan.asks.empty());
}

} // namespace

int main() {
    test_timestamped_annualized_volatility_weighting_and_caps();
    test_invalid_and_non_monotonic_samples_fail_closed();
    test_effective_bbo_subtracts_only_matching_managed_orders();
    test_bollinger_gate_thresholds_and_invalid_bands();
    test_planner_rejects_non_quote_and_accepts_effective_bbo();
    return 0;
}
