#pragma once

#include "deribit/market.hpp"
#include "deribit/order_reconciler.hpp"
#include "deribit/rate_limiter.hpp"
#include "deribit/strategy.hpp"
#include "deribit/ws_transport.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <map>

#include <vector>

namespace deribit {

enum class LifecycleState : std::uint8_t {
    Disconnected,
    Authenticating,
    Synchronizing,
    Live,
};

[[nodiscard]] std::string_view to_string(LifecycleState state) noexcept;

struct Credentials {
    std::string client_id;
    std::string client_secret;

    [[nodiscard]] bool complete() const noexcept {
        return !client_id.empty() && !client_secret.empty();
    }

    // Reads DERIBIT_CLIENT_ID and DERIBIT_CLIENT_SECRET. Values are never logged.
    [[nodiscard]] static Credentials from_environment();
};

enum class EngineEventKind : std::uint8_t {
    Lifecycle,
    Synchronization,
    QuotePlan,
    LimiterAdmission,
    OutboundRequest,
    TradingResponse,
};

struct EngineEvent {
    EngineEventKind kind{EngineEventKind::Lifecycle};
    std::string state;
    std::string method;
    std::string purpose;
    std::string empty_reason;
    std::string dated_instrument;
    std::string hedge_instrument;
    std::string error_message;
    std::uint64_t request_id{};
    std::int64_t exchange_code{};
    RequestPriority priority{RequestPriority::Snapshot};
    std::size_t queue_depth{};
    std::size_t bid_count{};
    std::size_t ask_count{};
    bool accepted{false};
    std::string order_id;
    std::string instrument_name;
    std::string direction;
    std::string order_state;
    double price_usd{};
    double amount_usd{};
    double filled_amount_usd{};
    double hedge_price_usd{};
    double hedge_amount_usd{};
    double basis_fraction{};
    double delta_mismatch_btc{};
    std::string label;
};

using EngineEventCallback = std::function<void(const EngineEvent&)>;

[[nodiscard]] std::string_view to_string(EngineEventKind kind) noexcept;

struct PendingRequest {
    std::string method;
    std::string purpose;
    std::string label;
    std::string order_id;
    std::string instrument_name;
    std::string mutation_identity;
    std::uint64_t generation{};
};

struct QueuedRequest {
    std::string method;
    std::string purpose;
    std::string label;
    std::string order_id;
    std::string instrument_name;
    std::string mutation_identity;
};

struct RiskConfig {
    // Zero disables a limit, preserving the historical behavior.
    double minimum_available_equity_btc{0.0};
    std::size_t max_working_orders{0};
    double max_signed_delta_usd{0.0};
    double max_notional_usd{0.0};
};

struct EngineConfig {
    std::string currency = "BTC";
    std::string instrument = "BTC-PERPETUAL";
    Credentials credentials;
    bool all_futures = true;
    bool monitor_mode = true;
    bool basis_mode{false};
    double basis_min_fraction{0.0005};
    double basis_max_delta_mismatch_btc{0.00002};
    bool bollinger_enabled{false};
    std::chrono::seconds heartbeat_interval{30};
    RateLimitConfig rate_limit;
    double rate_limit_safety_fraction{0.5};
    QuotePlannerConfig quote_planner;
    ReconcilerConfig reconciler;
    RiskConfig risk;
    EngineEventCallback event_callback;
};

 


class Engine {
public:
    explicit Engine(std::unique_ptr<ITransport> transport,
                    EngineConfig config = {});
    explicit Engine(ITransport& transport, EngineConfig config = {});
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Starts a connection. No order command is sent by start().
    void start();
    void stop();
    void disconnect();

    // Advances order admission without sleeping. Event-loop callers should
    // invoke this periodically and pass their monotonic clock value.
    void pump(RateLimitTimePoint now = RateLimitClock::now());

    // This is public so deterministic transports can drive the engine in tests.
    void on_text(std::string frame);
    void on_error(boost::system::error_code error);
    void on_connected();
    void on_closed();

    [[nodiscard]] LifecycleState state() const noexcept { return state_; }
    [[nodiscard]] bool quoting_enabled() const noexcept { return quoting_enabled_; }
    [[nodiscard]] bool synchronized() const noexcept;
    [[nodiscard]] std::size_t pending_request_count() const noexcept {
        return pending_.size();
    }
    [[nodiscard]] const OrderBook& order_book() const noexcept;
    [[nodiscard]] const TradingState& trading_state() const noexcept {
        return trading_state_;
    }
    [[nodiscard]] const std::optional<InstrumentMetadata>& instrument() const noexcept {
        return instrument_;
    }
    [[nodiscard]] const RateLimitConfig& effective_limiter_config() const noexcept {
        return limiter_.config();
    }

    enum class RequestPurpose : std::uint8_t {
        Authenticate,
        Heartbeat,
        Instruments,
        Positions,
        Account,
        Orders,
        CancelOnDisconnect,
        PublicSubscription,
        PrivateSubscription,
        TestRequest,
        CancelOrder,
        EditOrder,
        PlaceOrder,
    };

    struct InstrumentContext {
        InstrumentMetadata metadata;
        OrderBook book;
        BollingerGate bollinger_gate{};
        RollingReturnVolatility volatility{64};
        PriceUsd last_reference_price_usd{0.0};
        TimePoint last_market_time{};
        bool book_resync_in_flight{false};
    };

    void install_handlers();
    void reset_synchronization() noexcept;
    void send_request(RequestPurpose purpose, std::string method,
                      Json params = Json::object(),
                      std::string instrument_name = {});
    void queue_order_request(JsonRpcRequest request, RequestPriority priority,
                             RequestPurpose purpose, RateLimitTimePoint now,
                             std::string instrument_name = {});
    [[nodiscard]] std::optional<std::string> basis_dated_instrument() const;
    [[nodiscard]] bool basis_pair_ready() const;
    [[nodiscard]] std::optional<SpreadQuotePlan> make_basis_plan(
        std::string_view dated_instrument, std::string* empty_reason = nullptr) const;
    void reconcile_basis(RateLimitTimePoint now);
    void reset_basis_pair_state() noexcept;
    void reconcile(RateLimitTimePoint now);
    void mark_quote_dirty() noexcept;
    [[nodiscard]] QuotePlan make_plan(std::string_view instrument_name,
                                      std::string* empty_reason = nullptr) const;
    [[nodiscard]] std::vector<ManagedOrderView> managed_orders() const;
    [[nodiscard]] Json order_params(const ReconcileActionItem& action,
                                     const InstrumentContext& context) const;
    [[nodiscard]] bool risk_allows_action(const ReconcileActionItem& action) const;
    [[nodiscard]] static std::string mutation_identity(
        const ReconcileActionItem& action);
    void request_book_resync(std::string_view instrument_name);
    void begin_authentication();
    void begin_synchronization();
    void handle_response(const JsonRpcResponse& response);
    void handle_notification(const JsonRpcNotification& notification);
    void handle_subscription(const Json& params);
    void handle_heartbeat(const Json& params);
    void handle_instruments(const Json& result);
    void handle_positions(const Json& result);
    void handle_account(const Json& result);
    void handle_orders(const Json& result);
    void handle_book(std::string_view instrument_name, const Json& data);
    void emit_event(EngineEvent event) const;
    void set_state(LifecycleState state);
    [[nodiscard]] static std::string purpose_name(RequestPurpose purpose);
    [[nodiscard]] static bool is_trading_purpose(RequestPurpose purpose) noexcept;
    [[nodiscard]] std::optional<double> normalized_order_amount(
        double amount, const InstrumentMetadata* metadata = nullptr) const;
    void apply_trading_order(const Json& result, const PendingRequest& request);
    void maybe_mark_live();


    std::unique_ptr<ITransport> owned_transport_;
    ITransport* transport_ = nullptr;
    EngineConfig config_;
    RateLimiter limiter_;
    bool basis_hedge_pending_ = false;
    bool basis_hedge_accepted_ = false;
    bool basis_pair_blocked_ = false;
    QuotePlanner planner_;
    ReconcilerConfig reconciler_config_;
    LifecycleState state_ = LifecycleState::Disconnected;
    bool quoting_enabled_ = false;
    bool quote_dirty_ = false;
    bool instruments_synchronized_ = false;
    bool positions_synchronized_ = false;
    bool account_synchronized_ = false;
    bool orders_synchronized_ = false;
    bool stopped_ = false;
    std::uint64_t generation_ = 0;
    // Compatibility view for the configured default instrument.
    std::optional<InstrumentMetadata> instrument_;
    OrderBook book_;
    RollingVolatilityEstimator volatility_{64};
    PriceUsd last_reference_price_usd_{0.0};
    std::map<std::string, InstrumentContext> instruments_;
    TradingState trading_state_;
    RequestIdGenerator request_ids_;
    std::unordered_map<JsonRpcId, PendingRequest> pending_;
    std::unordered_map<JsonRpcId, QueuedRequest> queued_order_requests_;
    std::unordered_map<std::string, JsonRpcId> in_flight_mutations_;
    std::unordered_map<std::string, std::string> order_labels_;
};

}  // namespace deribit
