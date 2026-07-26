#include "deribit/json_rpc.hpp"

#include <limits>
#include <stdexcept>
#include <utility>

namespace deribit {
namespace {

bool valid_id(const Json& value) noexcept {
    if (value.is_number_unsigned()) {
        return true;
    }
    return value.is_number_integer() && value.get<std::int64_t>() >= 0;
}

JsonRpcId read_id(const Json& value) {
    if (!valid_id(value)) {
        throw std::invalid_argument("JSON-RPC id must be a non-negative integer");
    }
    if (value.is_number_unsigned()) {
        return value.get<JsonRpcId>();
    }
    const auto signed_id = value.get<std::int64_t>();
    if (static_cast<std::uint64_t>(signed_id) >
        std::numeric_limits<JsonRpcId>::max()) {
        throw std::invalid_argument("JSON-RPC id is out of range");
    }
    return static_cast<JsonRpcId>(signed_id);
}

void check_version(const Json& value) {
    if (!value.is_object() || !value.contains("jsonrpc") ||
        !value.at("jsonrpc").is_string() ||
        value.at("jsonrpc").get_ref<const std::string&>() != kJsonRpcVersion) {
        throw std::invalid_argument("JSON-RPC version must be 2.0");
    }
}

}  // namespace

RequestIdGenerator::RequestIdGenerator(JsonRpcId first) noexcept
    : next_id_(first == 0 ? 1 : first) {}

JsonRpcId RequestIdGenerator::next() noexcept {
    auto id = next_id_.fetch_add(1, std::memory_order_relaxed);
    if (id != 0) {
        return id;
    }
    id = next_id_.fetch_add(1, std::memory_order_relaxed);
    return id == 0 ? 1 : id;
}

JsonRpcRequest make_request(RequestIdGenerator& ids, std::string method, Json params) {
    return JsonRpcRequest{ids.next(), std::move(method), std::move(params)};
}

bool is_notification(const Json& value) noexcept {
    return value.is_object() && value.contains("jsonrpc") &&
           value.at("jsonrpc").is_string() &&
           value.at("jsonrpc").get_ref<const std::string&>() == kJsonRpcVersion &&
           value.contains("method") && value.at("method").is_string() &&
           !value.contains("id");
}

bool is_notification(std::string_view frame) noexcept {
    try {
        const auto value = Json::parse(frame, nullptr, false);
        return !value.is_discarded() && is_notification(value);
    } catch (...) {
        return false;
    }
}

std::expected<JsonRpcIncoming, JsonRpcParseError>
parse_incoming(std::string_view frame) noexcept {
    try {
        const auto value = Json::parse(frame);
        check_version(value);

        if (is_notification(value)) {
            JsonRpcNotification notification;
            from_json(value, notification);
            return notification;
        }

        if (!value.is_object() || !value.contains("id")) {
            throw std::invalid_argument("JSON-RPC response is missing id");
        }
        if (value.contains("method")) {
            throw std::invalid_argument("JSON-RPC request frames are not supported");
        }

        JsonRpcResponse response;
        from_json(value, response);
        return response;
    } catch (const std::exception& error) {
        return std::unexpected(JsonRpcParseError{error.what()});
    }
}

std::string serialize(const JsonRpcRequest& request) {
    Json value;
    to_json(value, request);
    return value.dump();
}

std::string serialize(const JsonRpcNotification& notification) {
    Json value;
    to_json(value, notification);
    return value.dump();
}

void to_json(Json& value, const JsonRpcError& error) {
    value = Json{{"code", error.code}, {"message", error.message}};
    if (error.data.has_value()) {
        value["data"] = *error.data;
    }
}

void from_json(const Json& value, JsonRpcError& error) {
    if (!value.is_object() || !value.contains("code") ||
        !value.at("code").is_number_integer() || !value.contains("message") ||
        !value.at("message").is_string()) {
        throw std::invalid_argument("invalid JSON-RPC error object");
    }
    error.code = value.at("code").get<std::int64_t>();
    error.message = value.at("message").get<std::string>();
    if (value.contains("data")) {
        error.data = value.at("data");
    } else {
        error.data.reset();
    }
}

void to_json(Json& value, const JsonRpcRequest& request) {
    if (request.id == 0) {
        throw std::invalid_argument("JSON-RPC request id must not be zero");
    }
    if (request.method.empty()) {
        throw std::invalid_argument("JSON-RPC method must not be empty");
    }
    value = Json{{"jsonrpc", kJsonRpcVersion},
                 {"id", request.id},
                 {"method", request.method},
                 {"params", request.params}};
}

void from_json(const Json& value, JsonRpcRequest& request) {
    check_version(value);
    if (!value.contains("id") || !value.contains("method") ||
        !value.at("method").is_string()) {
        throw std::invalid_argument("invalid JSON-RPC request object");
    }
    request.id = read_id(value.at("id"));
    request.method = value.at("method").get<std::string>();
    request.params = value.value("params", Json::object());
}

void to_json(Json& value, const JsonRpcResponse& response) {
    if (response.id == 0 || response.result.has_value() == response.error.has_value()) {
        throw std::invalid_argument("invalid JSON-RPC response envelope");
    }
    value = Json{{"jsonrpc", kJsonRpcVersion}, {"id", response.id}};
    if (response.error.has_value()) {
        value["error"] = *response.error;
    } else {
        value["result"] = *response.result;
    }
}

void from_json(const Json& value, JsonRpcResponse& response) {
    check_version(value);
    if (!value.contains("id") || !valid_id(value.at("id")) ||
        value.contains("result") == value.contains("error")) {
        throw std::invalid_argument("invalid JSON-RPC response envelope");
    }
    response.id = read_id(value.at("id"));
    if (value.contains("error")) {
        JsonRpcError error;
        from_json(value.at("error"), error);
        response.error = std::move(error);
        response.result.reset();
    } else {
        response.result = value.at("result");
        response.error.reset();
    }
}

void to_json(Json& value, const JsonRpcNotification& notification) {
    if (notification.method.empty()) {
        throw std::invalid_argument("JSON-RPC method must not be empty");
    }
    value = Json{{"jsonrpc", kJsonRpcVersion},
                 {"method", notification.method},
                 {"params", notification.params}};
}

void from_json(const Json& value, JsonRpcNotification& notification) {
    check_version(value);
    if (!is_notification(value)) {
        throw std::invalid_argument("invalid JSON-RPC notification envelope");
    }
    notification.method = value.at("method").get<std::string>();
    notification.params = value.value("params", Json::object());
}

}  // namespace deribit
