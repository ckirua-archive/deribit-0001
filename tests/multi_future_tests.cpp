#include "deribit/engine.hpp"
#include "deribit/json_rpc.hpp"
#include "deribit/strategy.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace deribit;

class FakeTransport final : public ITransport {
public:
    void set_handlers(TransportHandlers handlers) override {
        handlers_ = std::move(handlers);
    }

    void connect() override {
        open_ = true;
        if (handlers_.on_connected) handlers_.on_connected();
    }

    void send_text(std::string frame) override {
        sent_frames.push_back(std::move(frame));
    }

    void close() override { open_ = false; }

    [[nodiscard]] bool is_open() const noexcept override { return open_; }

    std::vector<std::string> sent_frames;

private:
    TransportHandlers handlers_;
    bool open_{false};
};

constexpr const char* kInstruments =
    R"([{"instrument_name":"BTC-PERPETUAL","kind":"future","tick_size":0.5,"contract_size":10.0},{"instrument_name":"BTC-QUARTERLY","kind":"future","tick_size":0.5,"contract_size":10.0}])";

void finish_shared_handshake(Engine& engine) {
    engine.start();
    engine.on_text(R"({"jsonrpc":"2.0","id":1,"result":{"access_token":"test-token"}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":2,"result":{}})");
    engine.on_text(std::string(R"({"jsonrpc":"2.0","id":3,"result":)") + kInstruments + "}");
    engine.on_text(R"({"jsonrpc":"2.0","id":4,"result":[]})");
    engine.on_text(R"({"jsonrpc":"2.0","id":5,"result":{"equity_btc":1.0}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":6,"result":[]})");
    engine.on_text(R"({"jsonrpc":"2.0","id":7,"result":{}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":8,"result":{}})");
}

Json public_subscription(const FakeTransport& transport) {
    for (const auto& frame : transport.sent_frames) {
        const auto value = Json::parse(frame);
        if (value.value("method", "") == "public/subscribe") {
            return value;
        }
    }
    return Json::object();
}

void test_public_subscription_contains_all_future_books() {
    FakeTransport transport;
    EngineConfig config;
    config.monitor_mode = true;
    Engine engine(transport, config);

    finish_shared_handshake(engine);

    const auto request = public_subscription(transport);
    assert(!request.empty());
    assert(request.contains("params"));
    assert(request.at("params").contains("channels"));
    const auto& channels = request.at("params").at("channels");
    assert(channels.is_array());
    assert(channels.size() == 2);
    assert(std::find(channels.begin(), channels.end(), "book.BTC-PERPETUAL.raw") !=
           channels.end());
    assert(std::find(channels.begin(), channels.end(), "book.BTC-QUARTERLY.raw") !=
           channels.end());
}

void test_separate_snapshots_reach_live_and_remain_independent() {
    FakeTransport transport;
    EngineConfig config;
    config.monitor_mode = true;
    Engine engine(transport, config);

    finish_shared_handshake(engine);
    engine.on_text(R"({"jsonrpc":"2.0","id":9,"result":{}})");
    assert(engine.state() == LifecycleState::Synchronizing);

    engine.on_text(
        R"({"jsonrpc":"2.0","method":"subscription","params":{"channel":"book.BTC-PERPETUAL.raw","data":{"type":"snapshot","change_id":100,"bids":[[64000.0,10.0]],"asks":[[64100.0,10.0]]}}})");
    engine.on_text(
        R"({"jsonrpc":"2.0","method":"subscription","params":{"channel":"book.BTC-QUARTERLY.raw","data":{"type":"snapshot","change_id":200,"bids":[[65000.0,20.0]],"asks":[[65100.0,20.0]]}}})");

    assert(engine.state() == LifecycleState::Live);
    assert(engine.synchronized());
    assert(engine.order_book().synchronized());
    assert(engine.order_book().change_id() == 100);
    assert(engine.order_book().best_bid()->price_usd == 64000.0);

    // A sequence gap in the quarterly stream invalidates only that context;
    // the configured perpetual compatibility view remains synchronized.
    engine.on_text(
        R"({"jsonrpc":"2.0","method":"subscription","params":{"channel":"book.BTC-QUARTERLY.raw","data":{"type":"change","change_id":202,"prev_change_id":999,"bids":[["change",65000.0,21.0]],"asks":[]}}})");

    assert(engine.state() == LifecycleState::Live);
    assert(engine.synchronized());
    assert(engine.order_book().synchronized());
    assert(engine.order_book().change_id() == 100);
    assert(engine.order_book().best_bid()->amount_usd == 10.0);
}

void test_universe_capacity_allocation_and_anchor_spacing() {
    InstrumentMetadata instrument;
    instrument.instrument_name = "BTC-PERPETUAL";
    instrument.kind = InstrumentKind::Future;
    instrument.tick_size_usd = 0.5;
    instrument.contract_size_usd = 10.0;
    instrument.active = true;

    OrderBook book;
    assert(book.apply_snapshot(BookSnapshot{
        10, {{99900.0, 10.0}}, {{100100.0, 10.0}}}));

    QuotePlannerConfig config;
    config.max_layers = 2;
    config.requested_layers = 2;
    config.market_impact_fraction = 0.0001;
    config.risk_charge_per_vol_fraction = 0.001;
    config.order_fraction_of_equity_btc = 0.2;
    config.minimum_order_usd = 1.0;
    const QuotePlanner planner(config);

    QuotePlanningInput one;
    one.instrument = &instrument;
    one.book = &book;
    one.account_equity_btc = 1.0;
    one.reference_price_usd = 100000.0;
    one.now = TimePoint{};
    one.monitor_mode = false;
    one.universe_size = 1;
    const auto single = planner.plan(one);

    auto two = one;
    two.universe_size = 2;
    const auto split = planner.plan(two);

    assert(single.bids.size() == 2);
    assert(single.asks.size() == 2);
    assert(split.bids.size() == 2);
    assert(split.asks.size() == 2);
    assert(std::abs(single.bids.front().amount_usd - 20000.0) < 1.0e-9);
    assert(std::abs(split.bids.front().amount_usd - 10000.0) < 1.0e-9);
    assert(std::abs(single.asks.front().amount_usd - 20000.0) < 1.0e-9);
    assert(std::abs(split.asks.front().amount_usd - 10000.0) < 1.0e-9);

    // With the minimum order amount binding, splitting the universe also
    // exposes the corresponding per-instrument capacity split.
    auto capacity_config = config;
    capacity_config.max_layers = 5;
    capacity_config.requested_layers = 5;
    capacity_config.order_fraction_of_equity_btc = 0.1;
    capacity_config.minimum_order_usd = 20000.0;
    const QuotePlanner capacity_planner(capacity_config);
    const auto capacity_single = capacity_planner.plan(one);
    const auto capacity_split = capacity_planner.plan(two);
    assert(capacity_single.bids.size() == 5);
    assert(capacity_split.bids.size() == 2);
    assert(capacity_single.asks.size() == 5);
    assert(capacity_split.asks.size() == 5);
    assert(std::abs(capacity_single.bids.front().amount_usd - 20000.0) < 1.0e-9);
    assert(std::abs(capacity_split.bids.front().amount_usd - 20000.0) < 1.0e-9);

    two.anchor_volatility_fraction = 1.0;
    const auto anchored = planner.plan(two);
    assert(anchored.bids.size() == 2);
    assert(anchored.asks.size() == 2);
    const auto bid_spacing = split.bids[0].price_usd - split.bids[1].price_usd;
    const auto anchored_bid_spacing =
        anchored.bids[0].price_usd - anchored.bids[1].price_usd;
    const auto ask_spacing = split.asks[1].price_usd - split.asks[0].price_usd;
    const auto anchored_ask_spacing =
        anchored.asks[1].price_usd - anchored.asks[0].price_usd;
    assert(anchored_bid_spacing > bid_spacing);
    assert(anchored_ask_spacing > ask_spacing);
}

}  // namespace

int main() {
    test_public_subscription_contains_all_future_books();
    test_separate_snapshots_reach_live_and_remain_independent();
    test_universe_capacity_allocation_and_anchor_spacing();
    return 0;
}
