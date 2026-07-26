#include "deribit/market.hpp"
#include "deribit/strategy.hpp"

#include <cassert>
#include <chrono>
#include <cmath>
#include <limits>

namespace {
using namespace deribit;
using namespace std::chrono_literals;

void expect_near(double actual, double expected, double tolerance = 1.0e-9) {
    assert(std::isfinite(actual));
    assert(std::abs(actual - expected) <= tolerance);
}

void test_order_book_snapshot_and_continuity() {
    OrderBook book;
    const BookSnapshot snapshot{
        10,
        {{99.0, 2.0}, {100.0, 1.0}},
        {{102.0, 3.0}, {101.0, 1.5}},
    };
    assert(book.apply_snapshot(snapshot));
    assert(book.synchronized());
    assert(book.change_id() == 10);
    assert((book.best_bid() == std::optional<BookLevel>{{100.0, 1.0}}));
    assert((book.best_ask() == std::optional<BookLevel>{{101.0, 1.5}}));

    const BookChange contiguous{
        11,
        10,
        {{BookSide::Bid, 100.0, 4.0}, {BookSide::Ask, 101.0, 0.0},
         {BookSide::Ask, 100.5, 2.0}},
    };
    assert(book.apply_change(contiguous));
    assert(book.synchronized());
    assert(book.change_id() == 11);
    assert((book.best_bid() == std::optional<BookLevel>{{100.0, 4.0}}));
    assert((book.best_ask() == std::optional<BookLevel>{{100.5, 2.0}}));

    const BookChange gap{13, 10, {{BookSide::Bid, 98.0, 1.0}}};
    assert(!book.apply_change(gap));
    assert(!book.synchronized());

    OrderBook crossed;
    assert(!crossed.apply_snapshot(BookSnapshot{1, {{101.0, 1.0}}, {{101.0, 1.0}}}));
    assert(!crossed.synchronized());
    OrderBook crossed_change;
    assert(crossed_change.apply_snapshot(
        BookSnapshot{1, {{100.0, 1.0}}, {{101.0, 1.0}}}));
    assert(!crossed_change.apply_change(
        BookChange{2, 1, {{BookSide::Bid, 101.5, 1.0}}}));
    assert(!crossed_change.synchronized());
}

void test_rolling_volatility_warmup_and_caps() {
    RollingReturnVolatility volatility(3, 0.10, 1.0);
    assert(volatility.size() == 0);
    assert(!volatility.full());
    expect_near(volatility.variance(), 0.0);
    assert(!volatility.add_return(std::numeric_limits<double>::quiet_NaN()));
    assert(volatility.add_return(0.50)); // clipped to +0.10
    assert(volatility.size() == 1);
    assert(!volatility.full());
    expect_near(volatility.variance(), 0.01);
    assert(volatility.add_return(-0.50)); // clipped to -0.10
    assert(volatility.add_return(0.50));
    assert(volatility.full());
    expect_near(volatility.variance(), 0.01);
    assert(volatility.add_return(0.0)); // rolling window drops the oldest return
    expect_near(volatility.variance(), (0.01 + 0.01) / 3.0);

    RollingReturnVolatility variance_capped(2, 1.0, 0.005);
    assert(variance_capped.add_return(0.20));
    assert(variance_capped.add_return(-0.20));
    expect_near(variance_capped.variance(), 0.005);
    expect_near(variance_capped.volatility(), std::sqrt(0.005));
    variance_capped.clear();
    assert(variance_capped.size() == 0);
    assert(!variance_capped.full());
}

void test_expiry_decayed_inventory_limits() {
    const auto now = TimePoint{};
    InventoryLimitConfig config;
    config.long_limit_fraction = 1.0;
    config.short_limit_fraction = 2.0;
    config.decay_per_day = 0.5;
    const auto perpetual = expiry_decayed_inventory_limits(
        2.0, 500.0, 1000.0, config, TimePoint{}, now);
    expect_near(perpetual.bid_capacity_btc, 1.5);
    expect_near(perpetual.ask_capacity_btc, 4.5);
    assert(perpetual.bid_capacity_btc > 0.0);
    assert(perpetual.ask_capacity_btc > 0.0);

    const auto future = expiry_decayed_inventory_limits(
        2.0, 500.0, 1000.0, config, now + std::chrono::days{2}, now);
    const auto decay = 1.0 - std::exp(-1.0);
    expect_near(future.bid_capacity_btc, 2.0 * decay - 0.5);
    expect_near(future.ask_capacity_btc, 4.0 * decay + 0.5);

    const auto expired_at = now + 1h;
    const auto expired = expiry_decayed_inventory_limits(
        2.0, 500.0, 1000.0, config, expired_at, expired_at + 1h);
    expect_near(expired.bid_capacity_btc, 0.0);
    expect_near(expired.ask_capacity_btc, 0.5);
}

void test_tick_rounding() {
    expect_near(tick_size_floor(100.07, 0.1), 100.0);
    expect_near(tick_size_ceil(100.01, 0.1), 100.1);
    assert(std::isnan(tick_size_floor(0.0, 0.1)));
    assert(std::isnan(tick_size_ceil(100.0, 0.0)));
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

OrderBook synchronized_book() {
    OrderBook book;
    assert(book.apply_snapshot(BookSnapshot{100, {{100.0, 100.0}}, {{101.0, 100.0}}}));
    return book;
}
QuotePlanningInput spread_input(const InstrumentMetadata& instrument,
                                const OrderBook& book, double reference_price_usd) {
    QuotePlanningInput input;
    input.instrument = &instrument;
    input.book = &book;
    input.reference_price_usd = reference_price_usd;
    input.now = TimePoint{};
    return input;
}

void test_spread_quote_plan_positive_basis() {
    const auto now = TimePoint{};
    auto dated_instrument = valid_instrument(now + std::chrono::days{30});
    dated_instrument.instrument_name = "BTC-30JUN27";
    dated_instrument.contract_size_usd = 10.0;
    dated_instrument.min_trade_amount_usd = 10.0;
    dated_instrument.lot_size_usd = 10.0;
    auto perp_instrument = valid_instrument(TimePoint{});
    perp_instrument.instrument_name = "BTC-PERPETUAL";
    perp_instrument.contract_size_usd = 10.0;
    perp_instrument.min_trade_amount_usd = 10.0;
    perp_instrument.lot_size_usd = 10.0;

    OrderBook dated_book;
    OrderBook perp_book;
    assert(dated_book.apply_snapshot(
        BookSnapshot{1, {{105.0, 1050.0}}, {{106.0, 1050.0}}}));
    assert(perp_book.apply_snapshot(
        BookSnapshot{1, {{99.0, 1000.0}}, {{100.0, 1000.0}}}));

    const auto dated = spread_input(dated_instrument, dated_book, 105.0);
    const auto perp = spread_input(perp_instrument, perp_book, 100.0);
    const auto plan = make_spread_quote_plan(dated, perp);
    assert(plan.has_value());
    assert(plan->dated.order.side == OrderSide::Sell);
    assert(plan->perp.order.side == OrderSide::Buy);
    assert(plan->dated.order.post_only);
    assert(plan->perp.order.post_only);
    expect_near(plan->dated.order.price_usd, 106.5);
    expect_near(plan->perp.order.price_usd, 98.5);
    assert(plan->dated.order.price_usd >= 106.5);
    assert(plan->dated.order.price_usd > 106.0);
    assert(plan->perp.order.price_usd <= 98.5);
    assert(plan->perp.order.price_usd < 99.0);
    assert(plan->dated.order.amount_usd > 0.0);
    assert(plan->perp.order.amount_usd > 0.0);
    assert(plan->delta_mismatch_btc <= 0.00002);
    expect_near(plan->dated.amount_btc,
                plan->dated.order.amount_usd / dated.reference_price_usd);
    expect_near(plan->perp.amount_btc,
                plan->perp.order.amount_usd / perp.reference_price_usd);
    expect_near(plan->basis_fraction, (106.5 - 98.5) / 98.5);
    assert(!make_spread_quote_plan(dated, perp, 0.09));
}

void test_spread_quote_plan_fails_closed_on_basis_bbo_and_liquidity() {
    const auto now = TimePoint{};
    auto dated_instrument = valid_instrument(now + std::chrono::days{30});
    dated_instrument.min_trade_amount_usd = 20.0;
    auto perp_instrument = valid_instrument(TimePoint{});
    auto dated_book = synchronized_book();
    auto perp_book = synchronized_book();

    auto dated = spread_input(dated_instrument, dated_book, 100.0);
    auto perp = spread_input(perp_instrument, perp_book, 100.0);
    assert(!make_spread_quote_plan(dated, perp, 0.03));

    EffectiveBbo missing_bbo;
    dated.effective_bbo = &missing_bbo;
    dated.book = nullptr;
    assert(!make_spread_quote_plan(dated, perp));

    EffectiveBbo invalid_bbo{
        BookLevel{std::numeric_limits<double>::quiet_NaN(), 100.0},
        BookLevel{101.0, 100.0},
    };
    dated.effective_bbo = &invalid_bbo;
    assert(!make_spread_quote_plan(dated, perp));

    dated.effective_bbo = nullptr;
    dated.book = &dated_book;
    assert(dated_book.apply_snapshot(
        BookSnapshot{2, {{110.0, 15.0}}, {{111.0, 15.0}}}));
    assert(!make_spread_quote_plan(dated, perp));

    EffectiveBbo zero_liquidity{
        BookLevel{110.0, 0.0},
        BookLevel{111.0, 15.0},
    };
    dated.effective_bbo = &zero_liquidity;
    dated.book = nullptr;
    assert(!make_spread_quote_plan(dated, perp));
}

void test_spread_quote_plan_rounds_asymmetric_legs() {
    const auto now = TimePoint{};
    auto dated_instrument = valid_instrument(now + std::chrono::days{30});
    dated_instrument.contract_size_usd = 1.0;
    dated_instrument.lot_size_usd = 37.0;
    auto perp_instrument = valid_instrument(TimePoint{});
    perp_instrument.contract_size_usd = 1.0;
    perp_instrument.lot_size_usd = 7.0;

    OrderBook dated_book;
    OrderBook perp_book;
    assert(dated_book.apply_snapshot(
        BookSnapshot{1, {{130.0, 1000.0}}, {{131.0, 1000.0}}}));
    assert(perp_book.apply_snapshot(
        BookSnapshot{1, {{100.0, 1000.0}}, {{101.0, 1000.0}}}));

    const auto dated = spread_input(dated_instrument, dated_book, 123.45);
    const auto perp = spread_input(perp_instrument, perp_book, 98.76);
    const auto plan = make_spread_quote_plan(dated, perp, 0.0005, 0.02);
    assert(plan.has_value());
    expect_near(plan->dated.order.amount_usd, 999.0);
    expect_near(plan->perp.order.amount_usd, 798.0);
    expect_near(plan->dated.amount_btc,
                plan->dated.order.amount_usd / dated.reference_price_usd);
    expect_near(plan->perp.amount_btc,
                plan->perp.order.amount_usd / perp.reference_price_usd);
    assert(plan->delta_mismatch_btc <= 0.02);
    assert(plan->delta_mismatch_btc >= 0.0);
}


void test_quote_planner_guards_and_ladder() {
    const auto now = TimePoint{};
    auto instrument = valid_instrument(now + std::chrono::days{30});
    auto book = synchronized_book();
    QuotePlanningInput input;
    input.instrument = &instrument;
    input.book = &book;
    input.account_equity_btc = 10.0;
    input.position_amount_usd = 0.0;
    input.reference_price_usd = 100.0;
    input.volatility_fraction = 0.0;
    input.now = now;

    QuotePlannerConfig config;
    config.requested_layers = 20;
    config.max_layers = 20;
    config.order_fraction_of_equity_btc = 0.01;
    config.minimum_order_usd = 10.0;
    config.inventory.decay_per_day = 0.1;
    const QuotePlanner planner(config);

    assert(planner.plan(input).empty()); // monitor mode is the safe default
    input.monitor_mode = false;
    book.clear();
    assert(planner.plan(input).empty()); // synchronization is required
    book = synchronized_book();
    input.book = &book;

    const auto plan = planner.plan(input);
    assert(plan.bids.size() == 5); // hard safety cap, regardless of requested/max layers
    assert(plan.asks.size() == 5);
    for (std::size_t i = 0; i < plan.bids.size(); ++i) {
        const auto& bid = plan.bids[i];
        const auto& ask = plan.asks[i];
        assert(bid.side == OrderSide::Buy);
        assert(ask.side == OrderSide::Sell);
        assert(bid.post_only && ask.post_only);
        expect_near(bid.amount_usd, 10.0);
        expect_near(ask.amount_usd, 10.0);
        assert(std::isfinite(bid.price_usd) && std::isfinite(ask.price_usd));
        assert(std::fmod(std::abs(bid.price_usd) + 1.0e-9, 0.5) < 1.0e-7);
        assert(std::fmod(std::abs(ask.price_usd) + 1.0e-9, 0.5) < 1.0e-7);
        if (i > 0) {
            assert(plan.bids[i - 1].price_usd - bid.price_usd >= 0.5 - 1.0e-9);
            assert(ask.price_usd - plan.asks[i - 1].price_usd >= 0.5 - 1.0e-9);
        }
    }
    assert(plan.bids.front().price_usd < plan.asks.front().price_usd);
}

} // namespace

int main() {
    test_order_book_snapshot_and_continuity();
    test_rolling_volatility_warmup_and_caps();
    test_expiry_decayed_inventory_limits();
    test_tick_rounding();
    test_spread_quote_plan_positive_basis();
    test_spread_quote_plan_fails_closed_on_basis_bbo_and_liquidity();
    test_spread_quote_plan_rounds_asymmetric_legs();
    test_quote_planner_guards_and_ladder();
    return 0;
}
