#include "deribit/engine.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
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

Json instrument(std::string name, double contract_size = 10.0,
                double minimum = 1.0, double lot_size = 1.0) {
    return Json{{"instrument_name", std::move(name)},
                {"kind", "future"},
                {"tick_size", 0.5},
                {"contract_size", contract_size},
                {"min_trade_amount_usd", minimum},
                {"lot_size_usd", lot_size},
                {"is_active", true}};
}

Json open_order(std::string id, std::string label, std::string direction = "buy",
                double price = 1.0, double amount = 10.0) {
    return Json{{"order_id", std::move(id)},
                {"instrument_name", "BTC-PERPETUAL"},
                {"direction", std::move(direction)},
                {"price", price},
                {"amount", amount},
                {"filled_amount", 0.0},
                {"order_state", "open"},
                {"label", std::move(label)},
                {"post_only", true}};
}

void synchronize(Engine& engine, const std::vector<Json>& instruments,
                 const Json& orders = Json::array(), bool send_books = true) {
    engine.start();
    assert(engine.state() == LifecycleState::Authenticating);
    engine.on_text(response(1, Json{{"access_token", "test-token"}}).dump());
    engine.on_text(response(2, Json::object()).dump());
    engine.on_text(response(3, instruments).dump());
    engine.on_text(response(4, Json::array()).dump());
    engine.on_text(response(5, Json{{"equity_btc", 1.0}, {"available_equity_btc", 1.0}}).dump());
    engine.on_text(response(6, orders).dump());
    engine.on_text(response(7, Json::object()).dump());
    engine.on_text(response(8, Json::object()).dump());
    engine.on_text(response(9, Json::object()).dump());

    if (!send_books) return;
    for (const auto& value : instruments) {
        const auto name = value.at("instrument_name").get<std::string>();
        engine.on_text(subscription("book." + name + ".raw",
                                    Json{{"type", "snapshot"},
                                         {"change_id", 100},
                                         {"bids", Json::array({Json::array({60000.0, 100.0})})},
                                         {"asks", Json::array({Json::array({60100.0, 100.0})})}})
                           .dump());
    }
    assert(engine.state() == LifecycleState::Live);
    assert(engine.synchronized());
}

std::size_t method_count(const FakeTransport& transport, std::string_view method) {
    std::size_t count = 0;
    for (const auto& frame : transport.sent_frames) {
        const auto value = Json::parse(frame);
        if (value.value("method", "") == method) ++count;
    }
    return count;
}

std::vector<Json> requests_with_method(const FakeTransport& transport, std::string_view method) {
    std::vector<Json> result;
    for (const auto& frame : transport.sent_frames) {
        const auto value = Json::parse(frame);
        if (value.value("method", "") == method) result.push_back(value);
    }
    return result;
}

void test_repeated_pump_book_and_order_events_do_not_duplicate_mutations() {
    FakeTransport transport;
    EngineConfig config;
    config.monitor_mode = false;
    config.quote_planner.requested_layers = 1;
    config.quote_planner.max_layers = 1;
    config.quote_planner.minimum_order_usd = 10.0;
    Engine engine(transport, config);
    synchronize(engine, {instrument("BTC-PERPETUAL")});

    const auto now = RateLimitClock::now();
    engine.pump(now);
    assert(method_count(transport, "private/buy") == 1);
    assert(method_count(transport, "private/sell") == 1);
    const auto places = method_count(transport, "private/buy") +
                        method_count(transport, "private/sell");

    // A repeated snapshot and pump must not enqueue another copy of either
    // still-in-flight place mutation.
    engine.on_text(subscription(
                         "book.BTC-PERPETUAL.raw",
                         Json{{"type", "snapshot"},
                              {"change_id", 100},
                              {"bids", Json::array({Json::array({60000.0, 100.0})})},
                              {"asks", Json::array({Json::array({60100.0, 100.0})})}})
                         .dump());
    engine.pump(now);
    engine.on_text(subscription(
                         "book.BTC-PERPETUAL.raw",
                         Json{{"type", "snapshot"},
                              {"change_id", 100},
                              {"bids", Json::array({Json::array({60000.0, 100.0})})},
                              {"asks", Json::array({Json::array({60100.0, 100.0})})}})
                         .dump());
    engine.pump(now);
    assert(method_count(transport, "private/buy") +
               method_count(transport, "private/sell") ==
           places);

    // Repeated order updates for the same managed order produce one edit,
    // even when each update marks the quote dirty again.
    const auto buy_request = requests_with_method(transport, "private/buy").front();
    const auto label = buy_request.at("params").at("label").get<std::string>();
    const auto update = subscription(
        "user.orders.BTC.raw",
        Json{{"order_id", "live-order"},
             {"instrument_name", "BTC-PERPETUAL"},
             {"direction", "buy"},
             {"price", 1.0},
             {"amount", 1.0},
             {"order_state", "open"},
             {"label", label},
             {"post_only", true}})
                            .dump();
    engine.on_text(update);
    engine.pump(now);
    assert(method_count(transport, "private/edit") == 1);
    engine.on_text(update);
    engine.pump(now);
    engine.on_text(update);
    engine.pump(now);
    assert(method_count(transport, "private/edit") == 1);
}

void test_book_gap_resync_is_targeted_and_deduplicated() {
    FakeTransport transport;
    EngineConfig config;
    config.monitor_mode = true;
    Engine engine(transport, config);
    synchronize(engine, {instrument("BTC-PERPETUAL"), instrument("ETH-PERPETUAL")});
    assert(engine.order_book().change_id() == 100);
    const auto before = transport.sent_frames.size();

    engine.on_text(subscription(
                         "book.ETH-PERPETUAL.raw",
                         Json{{"type", "change"},
                              {"change_id", 102},
                              {"prev_change_id", 999},
                              {"bids", Json::array({Json::array({"change", 3000.0, 2.0})})},
                              {"asks", Json::array({Json::array({"change", 3001.0, 2.0})})}})
                         .dump());
    assert(transport.sent_frames.size() == before + 1);
    auto resync = Json::parse(transport.sent_frames.back());
    assert(resync.at("method") == "public/subscribe");
    assert(resync.at("params").at("channels") ==
           Json::array({"book.ETH-PERPETUAL.raw"}));
    assert(engine.order_book().change_id() == 100);
    assert(engine.synchronized());

    // The same gap while the targeted request is outstanding is coalesced.
    engine.on_text(subscription(
                         "book.ETH-PERPETUAL.raw",
                         Json{{"type", "change"},
                              {"change_id", 102},
                              {"prev_change_id", 999},
                              {"bids", Json::array()},
                              {"asks", Json::array()}})
                         .dump());
    assert(transport.sent_frames.size() == before + 1);

    const auto resync_id = resync.at("id").get<std::uint64_t>();
    engine.on_text(response(resync_id, Json::object()).dump());
    engine.on_text(subscription(
                         "book.ETH-PERPETUAL.raw",
                         Json{{"type", "change"},
                              {"change_id", 103},
                              {"prev_change_id", 999},
                              {"bids", Json::array()},
                              {"asks", Json::array()}})
                         .dump());
    assert(transport.sent_frames.size() == before + 2);
    resync = Json::parse(transport.sent_frames.back());
    assert(resync.at("params").at("channels") ==
           Json::array({"book.ETH-PERPETUAL.raw"}));
}

void test_metadata_minimum_and_lot_normalize_outbound_order_amount() {
    FakeTransport transport;
    EngineConfig config;
    config.monitor_mode = false;
    config.quote_planner.requested_layers = 1;
    config.quote_planner.max_layers = 1;
    config.quote_planner.order_fraction_of_equity_btc = 0.0001;
    config.quote_planner.minimum_order_usd = 26.0;
    Engine engine(transport, config);
    synchronize(engine, {instrument("BTC-PERPETUAL", 3.0, 20.0, 7.0)});
    assert(engine.instrument().has_value());
    assert(engine.instrument()->min_trade_amount_usd == 20.0);
    assert(engine.instrument()->lot_size_usd == 7.0);

    engine.pump(RateLimitClock::now());
    const auto buys = requests_with_method(transport, "private/buy");
    const auto sells = requests_with_method(transport, "private/sell");
    assert(buys.size() == 1);
    assert(sells.size() == 1);
    // The planner requests 26 USD; the exchange contract/lot metadata uses a
    // seven-unit lot, so the outbound amount is floored to 21 USD.
    assert(buys.front().at("params").at("amount").get<double>() == 21.0);
    assert(sells.front().at("params").at("amount").get<double>() == 21.0);
}

void test_order_states_preserve_partial_and_terminal_accuracy() {
    FakeTransport transport;
    Engine engine(transport);
    synchronize(engine, {instrument("BTC-PERPETUAL")},
                Json::array({open_order("partial-order", "mm-bid-0"),
                             open_order("filled-order", "mm-ask-0", "sell"),
                             open_order("cancelled-order", "mm-bid-1"),
                             open_order("expired-order", "mm-ask-1", "sell")}));

    engine.on_text(subscription(
                         "user.orders.BTC.raw",
                         Json{{"order_id", "partial-order"},
                              {"order_state", "partially_filled"},
                              {"filled_amount", 4.0},
                              {"amount", 10.0},
                              {"direction", "buy"},
                              {"instrument_name", "BTC-PERPETUAL"}})
                         .dump());
    engine.on_text(subscription(
                         "user.orders.BTC.raw",
                         Json{{"order_id", "filled-order"},
                              {"order_state", "filled"},
                              {"filled_amount", 10.0},
                              {"amount", 10.0},
                              {"direction", "sell"},
                              {"instrument_name", "BTC-PERPETUAL"}})
                         .dump());
    engine.on_text(subscription(
                         "user.orders.BTC.raw",
                         Json{{"order_id", "cancelled-order"},
                              {"order_state", "cancelled"},
                              {"direction", "buy"},
                              {"instrument_name", "BTC-PERPETUAL"}})
                         .dump());
    engine.on_text(subscription(
                         "user.orders.BTC.raw",
                         Json{{"order_id", "expired-order"},
                              {"order_state", "expired"},
                              {"direction", "sell"},
                              {"instrument_name", "BTC-PERPETUAL"}})
                         .dump());

    const auto& orders = engine.trading_state().orders;
    assert(orders.at("partial-order").status == OrderStatus::PartiallyFilled);
    assert(orders.at("partial-order").filled_amount_usd == 4.0);
    assert(orders.at("filled-order").status == OrderStatus::Filled);
    assert(orders.at("filled-order").filled_amount_usd == 10.0);
    assert(orders.at("cancelled-order").status == OrderStatus::Cancelled);
    assert(orders.at("expired-order").status == OrderStatus::Expired);

    // A late terminal event for an unknown order is not allowed to create a
    // phantom working order.
    engine.on_text(subscription("user.orders.BTC.raw",
                                Json{{"order_id", "late-order"},
                                     {"order_state", "expired"}})
                       .dump());
    assert(!engine.trading_state().orders.contains("late-order"));
}

void test_repeated_stop_disconnect_is_harmless_and_quiesces_orders() {
    FakeTransport transport;
    EngineConfig config;
    config.monitor_mode = false;
    config.quote_planner.requested_layers = 1;
    config.quote_planner.max_layers = 1;
    Engine engine(transport, config);
    synchronize(engine, {instrument("BTC-PERPETUAL")});
    engine.pump(RateLimitClock::now());
    const auto before_disconnect = transport.sent_frames.size();
    assert(before_disconnect > 0);

    engine.disconnect();
    engine.disconnect();
    engine.pump(RateLimitClock::now());
    engine.on_text(subscription(
                         "book.BTC-PERPETUAL.raw",
                         Json{{"type", "snapshot"},
                              {"change_id", 101},
                              {"bids", Json::array({Json::array({60000.0, 100.0})})},
                              {"asks", Json::array({Json::array({60100.0, 100.0})})}})
                         .dump());
    assert(transport.sent_frames.size() == before_disconnect);

    engine.stop();
    engine.stop();
    engine.disconnect();
    engine.pump(RateLimitClock::now());
    assert(transport.sent_frames.size() == before_disconnect);
    assert(engine.state() == LifecycleState::Disconnected);
    assert(!transport.is_open());
}

void test_aggregate_risk_rejects_new_orders_but_allows_cancel() {
    FakeTransport transport;
    EngineConfig config;
    config.monitor_mode = false;
    config.quote_planner.requested_layers = 1;
    config.quote_planner.max_layers = 1;
    config.risk.max_notional_usd = 1.0;
    Engine engine(transport, config);
    synchronize(engine, {instrument("BTC-PERPETUAL")},
                Json::array({open_order("stale-order", "mm-stale", "buy", 59000.0, 10.0)}));

    engine.pump(RateLimitClock::now());
    assert(method_count(transport, "private/cancel") == 1);
    assert(method_count(transport, "private/buy") == 0);
    assert(method_count(transport, "private/sell") == 0);
}

}  // namespace

int main() {
    test_repeated_pump_book_and_order_events_do_not_duplicate_mutations();
    test_book_gap_resync_is_targeted_and_deduplicated();
    test_metadata_minimum_and_lot_normalize_outbound_order_amount();
    test_order_states_preserve_partial_and_terminal_accuracy();
    test_repeated_stop_disconnect_is_harmless_and_quiesces_orders();
    test_aggregate_risk_rejects_new_orders_but_allows_cancel();
}
