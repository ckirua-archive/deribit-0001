#include "deribit/engine.hpp"
#include "deribit/strategy.hpp"

#include <cassert>
#include <cmath>
#include <string>

namespace {
using namespace deribit;

void expect_near(double actual, double expected) {
    assert(std::isfinite(actual));
    assert(std::abs(actual - expected) <= 1.0e-9);
}

InstrumentMetadata perpetual_instrument(const std::string& name) {
    InstrumentMetadata instrument;
    instrument.instrument_name = name;
    instrument.kind = InstrumentKind::Future;
    instrument.tick_size_usd = 0.5;
    instrument.contract_size_usd = 10.0;
    instrument.active = true;
    return instrument;
}

OrderBook synchronized_book() {
    OrderBook book;
    assert(book.apply_snapshot(BookSnapshot{1, {{999.0, 100.0}}, {{1001.0, 100.0}}}));
    return book;
}

QuotePlanningInput planning_input(const InstrumentMetadata& instrument,
                                  const OrderBook& book) {
    QuotePlanningInput input;
    input.instrument = &instrument;
    input.book = &book;
    input.account_equity_btc = 1.0;
    input.reference_price_usd = 1000.0;
    input.now = TimePoint{};
    input.monitor_mode = false;
    return input;
}

void test_default_engine_config_is_btc_and_safe() {
    const EngineConfig config;
    assert(config.currency == "BTC");
    assert(config.instrument == "BTC-PERPETUAL");
    assert(config.quote_planner.minimum_order_usd == 10.0);
    assert(config.monitor_mode);
}

void test_btc_minimum_order_is_used_by_public_planner() {
    const EngineConfig config;
    const auto instrument = perpetual_instrument(config.instrument);
    const auto book = synchronized_book();

    auto input = planning_input(instrument, book);
    auto planner_config = config.quote_planner;
    planner_config.max_layers = 1;
    planner_config.requested_layers = 1;
    planner_config.order_fraction_of_equity_btc = 1.0e-6;
    const QuotePlanner planner(planner_config);

    const auto plan = planner.plan(input);
    assert(plan.bids.size() == 1);
    assert(plan.asks.size() == 1);
    expect_near(plan.bids.front().amount_usd, 10.0);
    expect_near(plan.asks.front().amount_usd, 10.0);
}

void test_eth_configuration_uses_one_usd_minimum() {
    EngineConfig config;
    config.currency = "ETH";
    config.instrument = "ETH-PERPETUAL";
    config.quote_planner.minimum_order_usd = 1.0;

    assert(config.currency == "ETH");
    assert(config.instrument == "ETH-PERPETUAL");
    assert(config.quote_planner.minimum_order_usd == 1.0);

    const auto instrument = perpetual_instrument(config.instrument);
    const auto book = synchronized_book();
    const auto input = planning_input(instrument, book);
    auto planner_config = config.quote_planner;
    planner_config.max_layers = 1;
    planner_config.requested_layers = 1;
    planner_config.order_fraction_of_equity_btc = 1.0e-6;
    const QuotePlanner planner(planner_config);

    const auto plan = planner.plan(input);
    assert(plan.bids.size() == 1);
    assert(plan.asks.size() == 1);
    expect_near(plan.bids.front().amount_usd, 1.0);
    expect_near(plan.asks.front().amount_usd, 1.0);
}

void test_planner_default_monitor_mode_is_fail_closed() {
    const EngineConfig config;
    const auto instrument = perpetual_instrument(config.instrument);
    const auto book = synchronized_book();
    auto input = planning_input(instrument, book);
    input.monitor_mode = true;

    const QuotePlanner planner(config.quote_planner);
    assert(planner.plan(input).empty());
}

}  // namespace

int main() {
    test_default_engine_config_is_btc_and_safe();
    test_btc_minimum_order_is_used_by_public_planner();
    test_eth_configuration_uses_one_usd_minimum();
    test_planner_default_monitor_mode_is_fail_closed();
    return 0;
}
