#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <nlohmann/json.hpp>

namespace deribit {

using Json = nlohmann::json;
using JsonRpcId = std::uint64_t;
inline constexpr std::string_view kJsonRpcVersion = "2.0";

struct JsonRpcError {
    std::int64_t code{};
    std::string message;
    std::optional<Json> data;

    friend bool operator==(const JsonRpcError&, const JsonRpcError&) = default;
};

struct JsonRpcRequest {
    JsonRpcId id{};
    std::string method;
    Json params = Json::object();

    friend bool operator==(const JsonRpcRequest&, const JsonRpcRequest&) = default;
};

struct JsonRpcResponse {
    JsonRpcId id{};
    std::optional<Json> result;
    std::optional<JsonRpcError> error;

    friend bool operator==(const JsonRpcResponse&, const JsonRpcResponse&) = default;
};

struct JsonRpcNotification {
    std::string method;
    Json params = Json::object();

    friend bool operator==(const JsonRpcNotification&, const JsonRpcNotification&) = default;
};

using JsonRpcIncoming = std::variant<JsonRpcResponse, JsonRpcNotification>;

struct JsonRpcParseError {
    std::string message;

    friend bool operator==(const JsonRpcParseError&, const JsonRpcParseError&) = default;
};

class RequestIdGenerator {
public:
    explicit RequestIdGenerator(JsonRpcId first = 1) noexcept;

    [[nodiscard]] JsonRpcId next() noexcept;

private:
    std::atomic<JsonRpcId> next_id_;
};

[[nodiscard]] JsonRpcRequest make_request(RequestIdGenerator& ids,
                                           std::string method,
                                           Json params = Json::object());

[[nodiscard]] bool is_notification(const Json& value) noexcept;
[[nodiscard]] bool is_notification(std::string_view frame) noexcept;

[[nodiscard]] std::expected<JsonRpcIncoming, JsonRpcParseError>
parse_incoming(std::string_view frame) noexcept;

[[nodiscard]] std::string serialize(const JsonRpcRequest& request);
[[nodiscard]] std::string serialize(const JsonRpcNotification& notification);

void to_json(Json& value, const JsonRpcError& error);
void from_json(const Json& value, JsonRpcError& error);
void to_json(Json& value, const JsonRpcRequest& request);
void from_json(const Json& value, JsonRpcRequest& request);
void to_json(Json& value, const JsonRpcResponse& response);
void from_json(const Json& value, JsonRpcResponse& response);
void to_json(Json& value, const JsonRpcNotification& notification);
void from_json(const Json& value, JsonRpcNotification& notification);

}  // namespace deribit
