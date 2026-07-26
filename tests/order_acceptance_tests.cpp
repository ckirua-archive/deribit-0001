#include "deribit/json_rpc.hpp"
#include "deribit/engine.hpp"

#include "deribit/order_reconciler.hpp"

#include <cassert>
#include <string>
#include <string_view>
#include <variant>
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
void synchronize_for_order_events(Engine& engine) {
    engine.start();
    engine.on_text(
        R"({"jsonrpc":"2.0","id":1,"result":{"access_token":"test-token"}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":2,"result":{}})");
    engine.on_text(
        R"({"jsonrpc":"2.0","id":3,"result":[{"instrument_name":"BTC-PERPETUAL","kind":"future","tick_size":0.5,"contract_size":10.0}]})");
    engine.on_text(R"({"jsonrpc":"2.0","id":4,"result":[]})");
    engine.on_text(R"({"jsonrpc":"2.0","id":5,"result":{"equity_btc":1.0}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":6,"result":[]})");
    engine.on_text(R"({"jsonrpc":"2.0","id":7,"result":{}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":8,"result":{}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":9,"result":{}})");
    engine.on_text(
        R"({"jsonrpc":"2.0","method":"subscription","params":{"channel":"book.BTC-PERPETUAL.raw","data":{"type":"snapshot","change_id":100,"bids":[[64000.0,10.0]],"asks":[[64100.0,10.0]]}}})");
    assert(engine.state() == LifecycleState::Live);
    assert(engine.synchronized());
}
void test_raw_book_change_applies_incrementally_and_rejects_gap() {
    FakeTransport transport;
    Engine engine(transport);
    engine.start();
    assert(transport.sent_frames.size() == 1);

    // Complete the deterministic authentication and synchronization handshake.
    engine.on_text(
        R"({"jsonrpc":"2.0","id":1,"result":{"access_token":"test-token"}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":2,"result":{}})");
    engine.on_text(
        R"({"jsonrpc":"2.0","id":3,"result":[{"instrument_name":"BTC-PERPETUAL","kind":"future","tick_size":0.5,"contract_size":10.0}]})");
    engine.on_text(R"({"jsonrpc":"2.0","id":4,"result":[]})");
    engine.on_text(R"({"jsonrpc":"2.0","id":5,"result":{"equity_btc":1.0}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":6,"result":[]})");
    engine.on_text(R"({"jsonrpc":"2.0","id":7,"result":{}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":8,"result":{}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":9,"result":{}})");
    assert(engine.state() == LifecycleState::Synchronizing);
    assert(!engine.synchronized());

    engine.on_text(
        R"({"jsonrpc":"2.0","method":"subscription","params":{"channel":"book.BTC-PERPETUAL.raw","data":{"type":"snapshot","change_id":100,"bids":[[100.0,10.0],[99.0,5.0]],"asks":[[101.0,8.0]]}}})");
    assert(engine.synchronized());
    assert(engine.order_book().change_id() == 100);

    // Raw change notifications retain side-specific action tuples and must be
    // applied to the existing snapshot rather than replacing it.
    engine.on_text(
        R"({"jsonrpc":"2.0","method":"subscription","params":{"channel":"book.BTC-PERPETUAL.raw","data":{"type":"change","change_id":101,"prev_change_id":100,"bids":[["change",100.0,11.0]],"asks":[["new",102.0,7.0]]}}})");
    assert(engine.synchronized());
    assert(engine.order_book().change_id() == 101);
    assert(engine.order_book().bids().size() == 2);
    assert(engine.order_book().bids()[0].price_usd == 100.0);
    assert(engine.order_book().bids()[0].amount_usd == 11.0);
    assert(engine.order_book().bids()[1].price_usd == 99.0);
    assert(engine.order_book().bids()[1].amount_usd == 5.0);
    assert(engine.order_book().asks().size() == 2);
    assert(engine.order_book().asks()[0].price_usd == 101.0);
    assert(engine.order_book().asks()[0].amount_usd == 8.0);
    assert(engine.order_book().asks()[1].price_usd == 102.0);
    assert(engine.order_book().asks()[1].amount_usd == 7.0);

    // A gap in the raw stream must invalidate synchronization instead of
    // being mistaken for another complete snapshot.
    engine.on_text(
        R"({"jsonrpc":"2.0","method":"subscription","params":{"channel":"book.BTC-PERPETUAL.raw","data":{"type":"change","change_id":103,"prev_change_id":999,"bids":[["change",99.0,6.0]],"asks":[["change",101.0,9.0]]}}})");
    assert(!engine.synchronized());
    assert(!engine.order_book().synchronized());
}



void test_success_response_preserves_order_acceptance() {
    const auto parsed = parse_incoming(
        R"({"jsonrpc":"2.0","id":41,"result":{"order":{"order_id":"order-accepted-1","instrument_name":"BTC-PERPETUAL","order_state":"open","label":"mm-bid-0","price":64000,"amount":10}}})");

    assert(parsed.has_value());
    assert(std::holds_alternative<JsonRpcResponse>(*parsed));
    const auto& response = std::get<JsonRpcResponse>(*parsed);
    assert(response.id == 41);
    assert(response.result.has_value());
    assert(!response.error.has_value());
    assert(response.result->contains("order"));
    const auto& order = response.result->at("order");
    assert(order.at("order_id").get<std::string>() == "order-accepted-1");
    assert(order.at("order_state").get<std::string>() == "open");
    assert(order.at("label").get<std::string>() == "mm-bid-0");
}

void test_error_response_is_classified_without_result() {
    const auto parsed = parse_incoming(
        R"({"jsonrpc":"2.0","id":42,"error":{"code":10004,"message":"invalid_params","data":{"reason":"post_only_would_execute"}}})");

    assert(parsed.has_value());
    assert(std::holds_alternative<JsonRpcResponse>(*parsed));
    const auto& response = std::get<JsonRpcResponse>(*parsed);
    assert(response.id == 42);
    assert(!response.result.has_value());
    assert(response.error.has_value());
    assert(response.error->code == 10004);
    assert(response.error->message == "invalid_params");
    assert(response.error->data.has_value());
    assert(response.error->data->at("reason").get<std::string>() ==
           "post_only_would_execute");
}

void test_trading_response_events_expose_order_details() {
    {
        FakeTransport transport;
        std::vector<EngineEvent> events;
        EngineConfig config;
        config.monitor_mode = false;
        config.quote_planner.max_layers = 1;
        config.quote_planner.requested_layers = 1;
        config.rate_limit.burst_capacity = 1;
        config.event_callback = [&](const EngineEvent& event) { events.push_back(event); };

        Engine engine(transport, config);
        synchronize_for_order_events(engine);
        engine.pump();

        const EngineEvent* order_request = nullptr;
        for (const auto& event : events) {
            if (event.kind == EngineEventKind::OutboundRequest &&
                event.purpose == "place_order") {
                order_request = &event;
                break;
            }
        }
        assert(order_request != nullptr);
        assert(order_request->method == "private/buy");
        const auto order_request_id = order_request->request_id;

        const auto response = std::string(R"({"jsonrpc":"2.0","id":)") +
                               std::to_string(order_request_id) +
                               R"(,"result":{"order":{"order_id":"order-event-accepted",)"
                               R"("instrument_name":"BTC-PERPETUAL","direction":"buy",)"
                               R"("price":64000.5,"amount":10.0,"order_state":"open",)"
                               R"("label":"mm-bid-0"}}})";
        engine.on_text(response);

        const EngineEvent* trading_response = nullptr;
        for (const auto& event : events) {
            if (event.kind == EngineEventKind::TradingResponse &&
                event.request_id == order_request_id) {
                trading_response = &event;
                break;
            }
        }
        assert(trading_response != nullptr);
        assert(trading_response->accepted);
        assert(trading_response->order_id == "order-event-accepted");
        assert(trading_response->direction == "buy");
        assert(trading_response->price_usd == 64000.5);
        assert(trading_response->amount_usd == 10.0);
        assert(trading_response->order_state == "open");
        assert(trading_response->label == "mm-bid-0");
    }

    {
        FakeTransport transport;
        std::vector<EngineEvent> events;
        constexpr std::string_view client_id = "rejected-client-id";
        constexpr std::string_view client_secret = "rejected-client-secret";
        EngineConfig config;
        config.credentials = Credentials{std::string(client_id), std::string(client_secret)};
        config.monitor_mode = false;
        config.quote_planner.max_layers = 1;
        config.quote_planner.requested_layers = 1;
        config.rate_limit.burst_capacity = 1;
        config.event_callback = [&](const EngineEvent& event) { events.push_back(event); };

        Engine engine(transport, config);
        synchronize_for_order_events(engine);
        engine.pump();

        const EngineEvent* order_request = nullptr;
        for (const auto& event : events) {
            if (event.kind == EngineEventKind::OutboundRequest &&
                event.purpose == "place_order") {
                order_request = &event;
                break;
            }
        }
        assert(order_request != nullptr);

        const auto order_request_id = order_request->request_id;
        const auto response = std::string(R"({"jsonrpc":"2.0","id":)") +
                               std::to_string(order_request_id) +
                               R"(,"error":{"code":10004,"message":"invalid_params"}})";
        engine.on_text(response);

        const EngineEvent* trading_response = nullptr;
        for (const auto& event : events) {
            if (event.kind == EngineEventKind::TradingResponse &&
                event.request_id == order_request_id) {
                trading_response = &event;
                break;
            }
        }
        assert(trading_response != nullptr);
        assert(!trading_response->accepted);
        assert(trading_response->exchange_code == 10004);
        assert(trading_response->error_message == "invalid_params");
        assert(trading_response->error_message.find(client_id) == std::string::npos);
        assert(trading_response->error_message.find(client_secret) == std::string::npos);
        assert(trading_response->order_id.empty());
        assert(trading_response->direction.empty());
        assert(trading_response->order_state.empty());
        assert(trading_response->label.empty());
    }
}

void test_telemetry_callback_throw_does_not_interrupt_order_processing() {
    FakeTransport transport;
    std::vector<EngineEvent> events;
    std::size_t callback_count = 0;
    EngineConfig config;
    config.monitor_mode = false;
    config.quote_planner.max_layers = 1;
    config.quote_planner.requested_layers = 1;
    config.rate_limit.burst_capacity = 1;
    config.event_callback = [&](const EngineEvent& event) {
        events.push_back(event);
        ++callback_count;
        throw 1;
    };

    Engine engine(transport, config);
    synchronize_for_order_events(engine);
    assert(engine.state() == LifecycleState::Live);
    assert(engine.synchronized());

    engine.pump();

    bool saw_order_request = false;
    for (const auto& frame : transport.sent_frames) {
        if (frame.find(R"("method":"private/buy")") != std::string::npos) {
            saw_order_request = true;
            break;
        }
    }
    assert(saw_order_request);
    assert(callback_count == events.size());
    assert(callback_count > 0);
    for (const auto& event : events) {
        assert(event.dated_instrument.size() <= 64);
        assert(event.hedge_instrument.size() <= 64);
    }
}

void test_response_envelope_cannot_be_both_success_and_error() {
    const auto parsed = parse_incoming(
        R"({"jsonrpc":"2.0","id":43,"result":{},"error":{"code":1,"message":"bad"}})");
    assert(!parsed.has_value());
}

void test_accepted_managed_order_is_not_replaced() {
    const QuotePlan desired{
        {{OrderSide::Buy, 64000.0, 10.0, true}},
        {},
    };
    const std::vector<ManagedOrderView> live{
        ManagedOrderView{"order-accepted-1", "BTC-PERPETUAL", OrderSide::Buy, "mm-bid-0",
                         64000.0, 10.0, true, OrderStatus::Open},
    };

    const auto actions = reconcile_orders(live, "BTC-PERPETUAL", desired);
    assert(actions.empty());
}

void test_reconciler_replaces_only_when_accepted_order_differs() {
    const QuotePlan desired{
        {{OrderSide::Buy, 64000.0, 10.0, true}},
        {},
    };
    const std::vector<ManagedOrderView> live{
        ManagedOrderView{"order-accepted-1", "BTC-PERPETUAL", OrderSide::Buy, "mm-bid-0",
                         63999.0, 10.0, true, OrderStatus::Open},
    };

    const auto actions = reconcile_orders(live, "BTC-PERPETUAL", desired);
    assert(actions.size() == 1);
    assert(actions.front().action == ReconcileAction::Edit);
    assert(actions.front().order_id == "order-accepted-1");
    assert(actions.front().label == "mm-bid-0");
    assert(actions.front().price_usd == 64000.0);
}
void test_quote_plan_event_reports_missing_bbo_reason() {
    FakeTransport transport;
    std::vector<EngineEvent> events;
    EngineConfig config;
    config.monitor_mode = false;
    config.event_callback = [&](const EngineEvent& event) { events.push_back(event); };

    Engine engine(transport, config);
    engine.start();
    engine.on_text(
        R"({"jsonrpc":"2.0","id":1,"result":{"access_token":"test-token"}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":2,"result":{}})");
    engine.on_text(
        R"({"jsonrpc":"2.0","id":3,"result":[{"instrument_name":"BTC-PERPETUAL","kind":"future","tick_size":0.5,"contract_size":10.0}]})");
    engine.on_text(R"({"jsonrpc":"2.0","id":4,"result":[]})");
    engine.on_text(R"({"jsonrpc":"2.0","id":5,"result":{"equity_btc":1.0}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":6,"result":[]})");
    engine.on_text(R"({"jsonrpc":"2.0","id":7,"result":{}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":8,"result":{}})");
    engine.on_text(R"({"jsonrpc":"2.0","id":9,"result":{}})");
    engine.on_text(
        R"({"jsonrpc":"2.0","method":"subscription","params":{"channel":"book.BTC-PERPETUAL.raw","data":{"type":"snapshot","change_id":100,"bids":[[100.0,10.0]],"asks":[]}}})");
    assert(engine.state() == LifecycleState::Live);
    assert(engine.synchronized());

    engine.pump();

    const EngineEvent* quote_plan = nullptr;
    for (const auto& event : events) {
        if (event.kind == EngineEventKind::QuotePlan) {
            quote_plan = &event;
        }
    }
    assert(quote_plan != nullptr);
    assert(quote_plan->bid_count == 0);
    assert(quote_plan->ask_count == 0);
    assert(!quote_plan->accepted);
    assert(!quote_plan->empty_reason.empty());
    assert(quote_plan->empty_reason != "empty");
    assert(quote_plan->empty_reason == "missing_bbo");
}



void test_observability_events_redact_credentials() {
    FakeTransport transport;
    std::vector<EngineEvent> events;
    constexpr std::string_view client_id = "client-id-must-not-be-emitted";
    constexpr std::string_view client_secret = "client-secret-must-not-be-emitted";

    EngineConfig config;
    config.credentials = Credentials{std::string(client_id), std::string(client_secret)};
    config.event_callback = [&](const EngineEvent& event) { events.push_back(event); };

    {
        Engine engine(transport, config);
        engine.start();
        assert(!transport.sent_frames.empty());
    }

    assert(!events.empty());
    bool saw_outbound = false;
    for (const auto& event : events) {
        saw_outbound = saw_outbound || event.kind == EngineEventKind::OutboundRequest;
        assert(event.state.find(client_id) == std::string::npos);
        assert(event.state.find(client_secret) == std::string::npos);
        assert(event.method.find(client_id) == std::string::npos);
        assert(event.method.find(client_secret) == std::string::npos);
        assert(event.purpose.find(client_id) == std::string::npos);
        assert(event.purpose.find(client_secret) == std::string::npos);
        assert(event.empty_reason.find(client_id) == std::string::npos);
        assert(event.empty_reason.find(client_secret) == std::string::npos);
        assert(event.error_message.find(client_id) == std::string::npos);
        assert(event.error_message.find(client_secret) == std::string::npos);
        assert(event.order_id.find(client_id) == std::string::npos);
        assert(event.order_id.find(client_secret) == std::string::npos);
        assert(event.direction.find(client_id) == std::string::npos);
        assert(event.direction.find(client_secret) == std::string::npos);
        assert(event.order_state.find(client_id) == std::string::npos);
        assert(event.order_state.find(client_secret) == std::string::npos);
        assert(event.label.find(client_id) == std::string::npos);
        assert(event.label.find(client_secret) == std::string::npos);
    }
    assert(saw_outbound);
}

}  // namespace

int main() {
    test_raw_book_change_applies_incrementally_and_rejects_gap();
    test_success_response_preserves_order_acceptance();
    test_error_response_is_classified_without_result();
    test_trading_response_events_expose_order_details();
    test_telemetry_callback_throw_does_not_interrupt_order_processing();
    test_response_envelope_cannot_be_both_success_and_error();
    test_accepted_managed_order_is_not_replaced();
    test_reconciler_replaces_only_when_accepted_order_differs();
    test_quote_plan_event_reports_missing_bbo_reason();
    test_observability_events_redact_credentials();
    return 0;
}
