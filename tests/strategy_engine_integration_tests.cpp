#include "deribit/engine.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace deribit;

class FakeTransport final : public ITransport {
public:
    void set_handlers(TransportHandlers handlers) override { handlers_ = std::move(handlers); }

    void connect() override {
        open_ = true;
        if (handlers_.on_connected) handlers_.on_connected();
    }

    void send_text(std::string frame) override { sent_frames.push_back(std::move(frame)); }

    void close() override { open_ = false; }

    [[nodiscard]] bool is_open() const noexcept override { return open_; }

    std::vector<std::string> sent_frames;

private:
    TransportHandlers handlers_;
    bool open_{false};
};

Json response(std::uint64_t id, Json result) {
    return Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

Json subscription(std::string channel, Json data) {
    return Json{{"jsonrpc", "2.0"},
                {"method", "subscription"},
                {"params", Json{{"channel", std::move(channel)}, {"data", std::move(data)}}}};
}

Json instrument() {
    return Json{{"instrument_name", "BTC-PERPETUAL"},
                {"kind", "future"},
                {"tick_size", 0.5},
                {"contract_size", 10.0},
                {"min_trade_amount_usd", 1.0},
                {"lot_size_usd", 1.0},
                {"is_active", true}};
}

Json open_bid_order(double price = 60000.0, double amount = 10.0) {
    return Json{{"order_id", "managed-bid-0"},
                {"instrument_name", "BTC-PERPETUAL"},
                {"direction", "buy"},
                {"price", price},
                {"amount", amount},
                {"filled_amount", 0.0},
                {"order_state", "open"},
                {"label", "mm-bid-0"},
                {"post_only", true}};
}

void synchronize(Engine& engine, const Json& orders = Json::array()) {
    engine.start();
    engine.on_text(response(1, Json{{"access_token", "test-token"}}).dump());
    engine.on_text(response(2, Json::object()).dump());
    engine.on_text(response(3, Json::array({instrument()})).dump());
    engine.on_text(response(4, Json::array()).dump());
    engine.on_text(response(5, Json{{"equity_btc", 1.0}, {"available_equity_btc", 1.0}}).dump());
    engine.on_text(response(6, orders).dump());
    engine.on_text(response(7, Json::object()).dump());
    engine.on_text(response(8, Json::object()).dump());
    engine.on_text(response(9, Json::object()).dump());
}

void send_snapshot(Engine& engine, double bid = 60000.0, double ask = 60100.0,
                   Json bids = Json::array()) {
    if (bids.empty()) bids = Json::array({Json::array({bid, 10.0})});
    engine.on_text(subscription(
                        "book.BTC-PERPETUAL.raw",
                        Json{{"type", "snapshot"},
                             {"change_id", 100},
                             {"bids", std::move(bids)},
                             {"asks", Json::array({Json::array({ask, 10.0})})}})
                       .dump());
}

void send_bid_observation(Engine& engine, ChangeId change_id, double bid = 60000.0,
                          double ask = 60100.0) {
    engine.on_text(subscription(
                        "book.BTC-PERPETUAL.raw",
                        Json{{"type", "change"},
                             {"change_id", change_id},
                             {"prev_change_id", change_id - 1},
                             {"bids", Json::array({Json::array({"change", bid, 10.0})})},
                             {"asks", Json::array({Json::array({"change", ask, 10.0})})}})
                       .dump());
}

std::size_t method_count(const FakeTransport& transport, std::string_view method) {
    std::size_t count = 0;
    for (const auto& frame : transport.sent_frames) {
        const auto value = Json::parse(frame);
        if (value.value("method", "") == method) ++count;
    }
    return count;
}

std::vector<Json> order_requests(const FakeTransport& transport) {
    std::vector<Json> requests;
    for (const auto& frame : transport.sent_frames) {
        const auto value = Json::parse(frame);
        const auto method = value.value("method", "");
        if (method == "private/buy" || method == "private/sell" || method == "private/edit" ||
            method == "private/cancel") {
            requests.push_back(value);
        }
    }
    return requests;
}

std::optional<EngineEvent> latest_quote_plan(const std::vector<EngineEvent>& events) {
    std::optional<EngineEvent> latest;
    for (const auto& event : events) {
        if (event.kind == EngineEventKind::QuotePlan) latest = event;
    }
    return latest;
}

EngineConfig quoting_config() {
    EngineConfig config;
    config.monitor_mode = false;
    config.quote_planner.max_layers = 1;
    config.quote_planner.requested_layers = 1;
    config.quote_planner.order_fraction_of_equity_btc = 0.01;
    config.quote_planner.minimum_order_usd = 1.0;
    return config;
}

void test_default_engine_config_keeps_bollinger_disabled() {
    FakeTransport transport;
    auto config = quoting_config();
    assert(!config.bollinger_enabled);

    std::vector<EngineEvent> events;
    config.event_callback = [&](const EngineEvent& event) { events.push_back(event); };
    Engine engine(transport, config);
    synchronize(engine);
    send_snapshot(engine);
    assert(engine.synchronized());

    engine.pump();
    const auto quote_plan = latest_quote_plan(events);
    assert(quote_plan.has_value());
    assert(quote_plan->bid_count == 1);
    assert(quote_plan->ask_count == 1);
    assert(method_count(transport, "private/buy") == 1);
    assert(method_count(transport, "private/sell") == 1);
}

void test_bollinger_gate_warms_up_then_allows_quotes() {
    FakeTransport transport;
    auto config = quoting_config();
    config.bollinger_enabled = true;

    std::vector<EngineEvent> events;
    config.event_callback = [&](const EngineEvent& event) { events.push_back(event); };
    Engine engine(transport, config);
    synchronize(engine);
    send_snapshot(engine);
    assert(engine.synchronized());

    // The snapshot and a few valid updates are still inside the gate's warmup.
    for (ChangeId change_id = 101; change_id <= 104; ++change_id) {
        send_bid_observation(engine, change_id);
    }
    engine.pump();
    auto quote_plan = latest_quote_plan(events);
    assert(quote_plan.has_value());
    assert(quote_plan->bid_count == 0);
    assert(quote_plan->ask_count == 0);
    assert(order_requests(transport).empty());

    // A full set of valid external bid observations makes the gate quote.
    for (ChangeId change_id = 105; change_id <= 136; ++change_id) {
        send_bid_observation(engine, change_id);
    }
    engine.pump();
    quote_plan = latest_quote_plan(events);
    assert(quote_plan.has_value());
    assert(quote_plan->bid_count == 1);
    assert(quote_plan->ask_count == 1);
    assert(method_count(transport, "private/buy") == 1);
    assert(method_count(transport, "private/sell") == 1);
}

void test_effective_bbo_removes_managed_top_order_before_planning() {
    FakeTransport transport;
    auto config = quoting_config();
    config.quote_planner.market_impact_fraction = 0.001;
    config.quote_planner.risk_charge_per_vol_fraction = 0.0;

    Engine engine(transport, config);
    synchronize(engine, Json::array({open_bid_order()}));
    send_snapshot(engine, 60000.0, 60100.0,
                  Json::array({Json::array({60000.0, 10.0}),
                               Json::array({59900.0, 10.0})}));
    assert(engine.synchronized());

    engine.pump();
    const auto requests = order_requests(transport);
    Json edit;
    for (const auto& request : requests) {
        if (request.value("method", "") == "private/edit") edit = request;
    }
    assert(!edit.is_null());
    assert(edit.at("params").at("order_id").get<std::string>() == "managed-bid-0");

    // With the managed 60000 bid removed, the effective BBO is 59900/60100.
    // QuotePlanner uses the effective midpoint, applies the one-sided impact,
    // and floors the result to the instrument tick.
    constexpr double effective_bid = 59900.0;
    constexpr double effective_ask = 60100.0;
    constexpr double market_impact_fraction = 0.001;
    constexpr double tick_size = 0.5;
    const double effective_reference = (effective_bid + effective_ask) / 2.0;
    const double expected_bid =
        tick_size_floor(effective_reference * std::exp(-market_impact_fraction), tick_size);
    const double raw_top_reference = (60000.0 + 60100.0) / 2.0;
    const double raw_top_bid =
        tick_size_floor(raw_top_reference * std::exp(-market_impact_fraction), tick_size);
    assert(edit.at("params").at("price").get<double>() == expected_bid);
    assert(expected_bid != raw_top_bid);
}

}  // namespace

int main() {
    test_default_engine_config_keeps_bollinger_disabled();
    test_bollinger_gate_warms_up_then_allows_quotes();
    test_effective_bbo_removes_managed_top_order_before_planning();
}
