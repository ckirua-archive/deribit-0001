#include "deribit/json_rpc.hpp"

#include <cassert>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using namespace deribit;

void test_request_serialization_and_ids() {
    RequestIdGenerator ids(41);
    const auto first = make_request(ids, "public/get_instruments",
                                    Json{{"currency", "BTC"}});
    const auto second = make_request(ids, "private/get_positions");
    assert(first.id == 41);
    assert(second.id == 42);

    const auto encoded = serialize(first);
    const auto value = Json::parse(encoded);
    assert(value.at("jsonrpc") == "2.0");
    assert(value.at("id") == 41);
    assert(value.at("method") == "public/get_instruments");
    assert(value.at("params").at("currency") == "BTC");

    JsonRpcRequest decoded;
    from_json(value, decoded);
    assert(decoded == first);

    JsonRpcRequest invalid{0, "public/test", Json::object()};
    bool threw = false;
    try {
        (void)serialize(invalid);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    assert(threw);
}

void test_out_of_order_response_parsing() {
    const auto later = parse_incoming(
        R"({"jsonrpc":"2.0","id":42,"result":{"order_id":"late"}})");
    const auto earlier = parse_incoming(
        R"({"jsonrpc":"2.0","id":7,"result":{"order_id":"early"}})");
    assert(later.has_value() && earlier.has_value());
    assert(std::holds_alternative<JsonRpcResponse>(*later));
    assert(std::holds_alternative<JsonRpcResponse>(*earlier));
    const auto& later_response = std::get<JsonRpcResponse>(*later);
    const auto& earlier_response = std::get<JsonRpcResponse>(*earlier);
    assert(later_response.id == 42);
    assert(earlier_response.id == 7);
    assert(later_response.result->at("order_id") == "late");
    assert(earlier_response.result->at("order_id") == "early");
}

void test_subscription_notification_classification() {
    const JsonRpcNotification notification{
        "subscription", Json{{"channel", "ticker.BTC-PERPETUAL.raw"}}};
    const auto encoded = serialize(notification);
    const auto value = Json::parse(encoded);
    assert(is_notification(value));
    assert(is_notification(std::string_view{encoded}));

    const auto incoming = parse_incoming(encoded);
    assert(incoming.has_value());
    assert(std::holds_alternative<JsonRpcNotification>(*incoming));
    const auto& decoded = std::get<JsonRpcNotification>(*incoming);
    assert(decoded == notification);

    const auto response = Json::parse(
        R"({"jsonrpc":"2.0","id":1,"result":{"channel":"subscription"}})");
    assert(!is_notification(response));
    assert(!is_notification(std::string_view{
        R"({"jsonrpc":"2.0","method":"subscription","id":1})"}));
}

void test_error_and_malformed_envelopes() {
    const auto error_frame = parse_incoming(
        R"({"jsonrpc":"2.0","id":9,"error":{"code":-32000,"message":"denied","data":{"reason":"test"}}})");
    assert(error_frame.has_value());
    assert(std::holds_alternative<JsonRpcResponse>(*error_frame));
    const auto& response = std::get<JsonRpcResponse>(*error_frame);
    assert(response.id == 9);
    assert(response.error.has_value());
    assert(response.error->code == -32000);
    assert(response.error->message == "denied");
    assert(response.error->data->at("reason") == "test");
    assert(!response.result.has_value());

    const auto malformed = parse_incoming(
        R"({"jsonrpc":"2.0","id":3,"result":{},"error":{"code":1,"message":"both"}})");
    assert(!malformed.has_value());
    const auto request_frame = parse_incoming(
        R"({"jsonrpc":"2.0","id":3,"method":"public/test"})");
    assert(!request_frame.has_value());
}

} // namespace

int main() {
    test_request_serialization_and_ids();
    test_out_of_order_response_parsing();
    test_subscription_notification_classification();
    test_error_and_malformed_envelopes();
    return 0;
}
