#include "deribit/engine.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace deribit {
namespace {

using Json = nlohmann::json;

bool has_number(const Json& value, std::string_view key) {
    return value.is_object() && value.contains(key) && value[key].is_number();
}

double number_or(const Json& value, std::string_view key, double fallback = 0.0) {
    return has_number(value, key) ? value[key].get<double>() : fallback;
}

std::optional<RateLimitConfig> conservative_rate_limit(
    const Json& result, const RateLimitConfig& local, double safety_fraction) {
    if (!std::isfinite(safety_fraction) || safety_fraction <= 0.0 ||
        !std::isfinite(local.sustained_requests_per_second) ||
        local.sustained_requests_per_second <= 0.0 || !result.is_object() ||
        !result.contains("limits") || !result["limits"].is_object()) {
        return std::nullopt;
    }
    const auto& limits = result["limits"];
    if (!limits.contains("matching_engine") || !limits["matching_engine"].is_object()) {
        return std::nullopt;
    }
    const auto& matching_engine = limits["matching_engine"];
    if (!matching_engine.contains("trading") || !matching_engine["trading"].is_object()) {
        return std::nullopt;
    }
    const auto& trading = matching_engine["trading"];
    if (!trading.contains("total") || !trading["total"].is_object()) {
        return std::nullopt;
    }
    const auto& total = trading["total"];
    if (!has_number(total, "rate") || !has_number(total, "burst")) {
        return std::nullopt;
    }

    const double remote_rate = total["rate"].get<double>();
    const double remote_burst = total["burst"].get<double>();
    if (!std::isfinite(remote_rate) || remote_rate <= 0.0 ||
        !std::isfinite(remote_burst) || remote_burst <= 0.0) {
        return std::nullopt;
    }

    const long double scaled_rate =
        static_cast<long double>(remote_rate) * static_cast<long double>(safety_fraction);
    const long double scaled_burst =
        std::floor(static_cast<long double>(remote_burst) *
                   static_cast<long double>(safety_fraction));
    if (!std::isfinite(scaled_rate) || scaled_rate <= 0.0L ||
        !std::isfinite(scaled_burst) || scaled_burst < 0.0L) {
        return std::nullopt;
    }

    RateLimitConfig effective = local;
    const long double local_rate =
        static_cast<long double>(local.sustained_requests_per_second);
    const long double bounded_rate = std::min(local_rate, scaled_rate);
    if (bounded_rate <= static_cast<long double>(std::numeric_limits<double>::max())) {
        effective.sustained_requests_per_second = static_cast<double>(bounded_rate);
    }

    const long double minimum_burst = std::max(1.0L, scaled_burst);
    const auto remote_burst_limit =
        minimum_burst >= static_cast<long double>(std::numeric_limits<std::size_t>::max())
            ? std::numeric_limits<std::size_t>::max()
            : static_cast<std::size_t>(minimum_burst);
    effective.burst_capacity = std::min(local.burst_capacity, remote_burst_limit);
    return effective;
}

std::string string_or(const Json& value, std::string_view key) {
    if (value.is_object() && value.contains(key) && value[key].is_string()) {
        return value[key].get<std::string>();
    }
    return {};
}

bool bool_or(const Json& value, std::string_view key, bool fallback = false) {
    if (value.is_object() && value.contains(key) && value[key].is_boolean()) {
        return value[key].get<bool>();
    }
    return fallback;
}

std::optional<BookLevel> parse_level(const Json& value) {
    if (value.is_array() && value.size() >= 2 && value[0].is_number() &&
        value[1].is_number()) {
        return BookLevel{value[0].get<double>(), value[1].get<double>()};
    }
    if (value.is_array() && value.size() >= 3 && value[1].is_number() &&
        value[2].is_number()) {
        return BookLevel{value[1].get<double>(), value[2].get<double>()};
    }
    if (value.is_object() && value.contains("price") && value.contains("amount") &&
        value["price"].is_number() && value["amount"].is_number()) {
        return BookLevel{value["price"].get<double>(), value["amount"].get<double>()};
    }
    return std::nullopt;
}

std::optional<TimePoint> parse_expiration(const Json& value) {
    if (!has_number(value, "expiration_timestamp")) {
        return std::nullopt;
    }
    const auto milliseconds = value["expiration_timestamp"].get<std::int64_t>();
    using Duration = TimePoint::duration;
    const auto max_milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(Duration::max()).count();
    const auto min_milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(Duration::min()).count();
    if (milliseconds > max_milliseconds) return TimePoint::max();
    if (milliseconds < min_milliseconds) return TimePoint::min();
    return TimePoint{
        std::chrono::duration_cast<Duration>(std::chrono::milliseconds{milliseconds})};
}

OrderStatus parse_order_status(std::string_view status) {
    if (status == "open" || status == "untriggered") return OrderStatus::Open;
    if (status == "partially_filled" || status == "partially-filled" ||
        status == "partiallyfilled" || status == "partial") {
        return OrderStatus::PartiallyFilled;
    }
    if (status == "filled") return OrderStatus::Filled;
    if (status == "cancelled" || status == "canceled") return OrderStatus::Cancelled;
    if (status == "rejected") return OrderStatus::Rejected;
    if (status == "expired") return OrderStatus::Expired;
    if (status == "invalidated" || status == "invalidated_by_system") {
        return OrderStatus::Invalidated;
    }
    return OrderStatus::Unknown;
}

bool is_terminal_order_status(OrderStatus status) noexcept {
    return status == OrderStatus::Filled || status == OrderStatus::Cancelled ||
           status == OrderStatus::Rejected || status == OrderStatus::Expired ||
           status == OrderStatus::Invalidated;
}

void update_order(OrderState& order, const Json& value) {
    if (!value.is_object()) return;
    if (const auto id = string_or(value, "order_id"); !id.empty()) order.order_id = id;
    if (const auto name = string_or(value, "instrument_name"); !name.empty()) {
        order.instrument_name = name;
    }
    const auto direction = string_or(value, "direction");
    if (direction == "sell") order.side = OrderSide::Sell;
    if (direction == "buy") order.side = OrderSide::Buy;
    if (has_number(value, "price")) order.price_usd = number_or(value, "price");
    if (has_number(value, "amount")) order.amount_usd = number_or(value, "amount");
    if (has_number(value, "filled_amount")) {
        order.filled_amount_usd = number_or(value, "filled_amount");
    }
    order.post_only = bool_or(value, "post_only", order.post_only);
    const auto status = string_or(value, "order_state");
    if (!status.empty()) order.status = parse_order_status(status);
}

std::string bounded_text(std::string value, std::size_t limit = 256) {
    if (value.size() > limit) value.resize(limit);
    return value;
}
bool is_managed_label(std::string_view label) {
    return label.starts_with("mm-bid") || label.starts_with("mm-ask") ||
           label == "basis-hedge" || label == "basis-dated";
}

}  // namespace

std::string_view to_string(LifecycleState state) noexcept {
    switch (state) {
        case LifecycleState::Disconnected: return "Disconnected";
        case LifecycleState::Authenticating: return "Authenticating";
        case LifecycleState::Synchronizing: return "Synchronizing";
        case LifecycleState::Live: return "Live";
    }
    return "Disconnected";
}

std::string_view to_string(EngineEventKind kind) noexcept {
    switch (kind) {
        case EngineEventKind::Lifecycle: return "lifecycle";
        case EngineEventKind::Synchronization: return "synchronization";
        case EngineEventKind::QuotePlan: return "quote_plan";
        case EngineEventKind::LimiterAdmission: return "limiter_admission";
        case EngineEventKind::OutboundRequest: return "outbound_request";
        case EngineEventKind::TradingResponse: return "trading_response";
    }
    return "lifecycle";
}

Credentials Credentials::from_environment() {
    Credentials credentials;
    if (const char* id = std::getenv("DERIBIT_CLIENT_ID")) credentials.client_id = id;
    if (const char* secret = std::getenv("DERIBIT_CLIENT_SECRET")) {
        credentials.client_secret = secret;
    }
    return credentials;
}

void Engine::emit_event(EngineEvent event) const {
    if (!config_.event_callback) return;
    auto redact_known = [](std::string& text, const auto& values) {
        for (const auto& [secret, ignored] : values) {
            if (secret.empty()) continue;
            std::size_t position = 0;
            while ((position = text.find(secret, position)) != std::string::npos) {
                text.replace(position, secret.size(), "[redacted]");
                position += 10;
            }
        }
    };
    redact_known(event.error_message, order_labels_);
    redact_known(event.error_message, trading_state_.orders);
    if (!config_.event_callback) return;
    event.state = bounded_text(std::move(event.state), 64);
    event.method = bounded_text(std::move(event.method), 64);
    event.purpose = bounded_text(std::move(event.purpose), 64);
    event.empty_reason = bounded_text(std::move(event.empty_reason), 128);
    event.dated_instrument = bounded_text(std::move(event.dated_instrument), 64);
    event.hedge_instrument = bounded_text(std::move(event.hedge_instrument), 64);
    event.instrument_name = bounded_text(std::move(event.instrument_name), 64);
    if (!std::isfinite(event.filled_amount_usd)) event.filled_amount_usd = 0.0;
    event.error_message = bounded_text(std::move(event.error_message), 256);
    try {
        config_.event_callback(event);
    } catch (...) {
        // Observability must never interrupt transport or order processing.
    }
}

void Engine::set_state(LifecycleState state) {
    if (state_ == state) return;
    state_ = state;
    emit_event(EngineEvent{.kind = EngineEventKind::Lifecycle,
                           .state = std::string(to_string(state_))});
}

std::string Engine::purpose_name(RequestPurpose purpose) {
    switch (purpose) {
        case RequestPurpose::Authenticate: return "authenticate";
        case RequestPurpose::Heartbeat: return "heartbeat";
        case RequestPurpose::Instruments: return "instruments";
        case RequestPurpose::Positions: return "positions";
        case RequestPurpose::Account: return "account";
        case RequestPurpose::Orders: return "orders";
        case RequestPurpose::CancelOnDisconnect: return "cancel_on_disconnect";
        case RequestPurpose::PublicSubscription: return "public_subscription";
        case RequestPurpose::PrivateSubscription: return "private_subscription";
        case RequestPurpose::TestRequest: return "test_request";
        case RequestPurpose::CancelOrder: return "cancel_order";
        case RequestPurpose::EditOrder: return "edit_order";
        case RequestPurpose::PlaceOrder: return "place_order";
    }
    return "unknown";
}

bool Engine::is_trading_purpose(RequestPurpose purpose) noexcept {
    return purpose == RequestPurpose::CancelOrder || purpose == RequestPurpose::EditOrder ||
           purpose == RequestPurpose::PlaceOrder;
}

std::optional<double> Engine::normalized_order_amount(
    double amount, const InstrumentMetadata* metadata) const {
    if (!std::isfinite(amount) || amount <= 0.0) return std::nullopt;
    const auto* contract = metadata;
    if (contract == nullptr && instrument_) contract = &*instrument_;
    if (contract != nullptr) {
        const auto minimum = contract->min_trade_amount_usd;
        if (std::isfinite(minimum) && minimum > 0.0 && amount < minimum) return std::nullopt;
        double step = 0.0;
        if (std::isfinite(contract->contract_size_usd) && contract->contract_size_usd > 0.0) {
            step = contract->contract_size_usd;
        }
        if (std::isfinite(contract->lot_size_usd) && contract->lot_size_usd > 0.0) {
            step = std::max(step, contract->lot_size_usd);
        }
        if (step > 0.0) {
            amount = std::floor(amount / step) * step;
        }
    }
    return std::isfinite(amount) && amount > 0.0 ? std::optional<double>(amount)
                                                 : std::nullopt;
}

void Engine::apply_trading_order(const Json& result, const PendingRequest& request) {
    if (!result.is_object() || !result.contains("order") || !result["order"].is_object()) {
        return;
    }
    const auto& value = result["order"];
    const auto response_id = string_or(value, "order_id");
    const auto id = response_id.empty() ? request.order_id : response_id;
    if (id.empty()) return;
    const auto parsed_status = parse_order_status(string_or(value, "order_state"));
    auto existing = trading_state_.orders.find(id);
    if (existing == trading_state_.orders.end() && is_terminal_order_status(parsed_status)) {
        // A late terminal response must never create a working order.
        order_labels_.erase(id);
        return;
    }
    if (existing == trading_state_.orders.end()) {
        existing = trading_state_.orders.emplace(id, OrderState{}).first;
    }
    auto& order = existing->second;
    if (order.instrument_name.empty()) {
        order.instrument_name = request.instrument_name.empty()
                                    ? config_.instrument
                                    : request.instrument_name;
    }
    order.order_id = id;
    update_order(order, value);
    if (const auto label = string_or(value, "label"); !label.empty()) {
        order_labels_[id] = label;
    } else if (!request.label.empty()) {
        order_labels_[id] = request.label;
    }
    mark_quote_dirty();
}

Engine::Engine(std::unique_ptr<ITransport> transport, EngineConfig config)
    : owned_transport_(std::move(transport)),
      transport_(owned_transport_.get()),
      config_(std::move(config)),
      limiter_(config_.rate_limit),
      planner_(config_.quote_planner),
      reconciler_config_(config_.reconciler) {
    if (transport_ == nullptr) throw std::invalid_argument("engine requires a transport");
    install_handlers();
}

Engine::Engine(ITransport& transport, EngineConfig config)
    : transport_(&transport),
      config_(std::move(config)),
      limiter_(config_.rate_limit),
      planner_(config_.quote_planner),
      reconciler_config_(config_.reconciler) {
    install_handlers();
}

const OrderBook& Engine::order_book() const noexcept {
    if (const auto it = instruments_.find(config_.instrument); it != instruments_.end()) {
        return it->second.book;
    }
    return book_;
}

Engine::~Engine() {
    stopped_ = true;
    ++generation_;
    if (transport_ != nullptr) {
        transport_->set_handlers({});
        if (transport_->is_open()) transport_->close();
    }
}

void Engine::install_handlers() {
    TransportHandlers handlers;
    handlers.on_text = [this](std::string frame) { on_text(std::move(frame)); };
    handlers.on_error = [this](boost::system::error_code error) { on_error(error); };
    handlers.on_connected = [this] { on_connected(); };
    handlers.on_closed = [this] { on_closed(); };
    transport_->set_handlers(std::move(handlers));
}
void Engine::reset_basis_pair_state() noexcept {
    basis_hedge_pending_ = false;
    basis_hedge_accepted_ = false;
    basis_pair_blocked_ = false;
}


void Engine::reset_synchronization() noexcept {
    reset_basis_pair_state();
    quoting_enabled_ = false;
    quote_dirty_ = false;
    instruments_synchronized_ = false;
    positions_synchronized_ = false;
    account_synchronized_ = false;
    orders_synchronized_ = false;
    instruments_.clear();
    instrument_.reset();
    book_.clear();
    volatility_.clear();
    last_reference_price_usd_ = 0.0;
    trading_state_ = {};
    pending_.clear();
    queued_order_requests_.clear();
    in_flight_mutations_.clear();
    order_labels_.clear();
    limiter_.clear();
}

void Engine::start() {
    if (!stopped_ && state_ != LifecycleState::Disconnected) return;
    stopped_ = false;
    ++generation_;
    reset_synchronization();
    set_state(LifecycleState::Disconnected);
    transport_->connect();
}

void Engine::stop() {
    if (stopped_) return;
    stopped_ = true;
    ++generation_;
    quoting_enabled_ = false;
    set_state(LifecycleState::Disconnected);
    reset_synchronization();
    if (transport_->is_open()) transport_->close();
}

void Engine::disconnect() {
    if (stopped_) return;
    quoting_enabled_ = false;
    set_state(LifecycleState::Disconnected);
    reset_synchronization();
    if (transport_->is_open()) transport_->close();
}

void Engine::on_connected() {
    if (stopped_ || state_ != LifecycleState::Disconnected) return;
    begin_authentication();
}

void Engine::on_closed() {
    if (stopped_) return;
    quoting_enabled_ = false;
    set_state(LifecycleState::Disconnected);
    reset_synchronization();
}

void Engine::on_error(boost::system::error_code) {
    if (!stopped_) disconnect();
}
void Engine::send_request(RequestPurpose purpose, std::string method, Json params,
                          std::string instrument_name) {
    if (stopped_ || !transport_->is_open()) return;
    auto request = make_request(request_ids_, std::move(method), std::move(params));
    const PendingRequest metadata{request.method, purpose_name(purpose), {}, {}, 
                                  std::move(instrument_name), {}, generation_};
    pending_.emplace(request.id, metadata);
    transport_->send(request);
    emit_event(EngineEvent{.kind = EngineEventKind::OutboundRequest,
                           .method = metadata.method,
                           .purpose = metadata.purpose,
                           .request_id = request.id,
                           .accepted = true});
}

void Engine::queue_order_request(JsonRpcRequest request, RequestPriority priority,
                                 RequestPurpose purpose, RateLimitTimePoint now,
                                 std::string instrument_name) {
    const auto order_id = request.params.is_object()
                              ? string_or(request.params, "order_id")
                              : std::string{};
    const auto label = request.params.is_object()
                           ? string_or(request.params, "label")
                           : std::string{};
    std::string identity;
    if (purpose == RequestPurpose::CancelOrder || purpose == RequestPurpose::EditOrder) {
        identity = purpose == RequestPurpose::CancelOrder ? "cancel:" : "edit:";
        identity += order_id;
    } else {
        identity = "place:" + instrument_name + ":" + label;
    }
    if (!identity.empty() && in_flight_mutations_.contains(identity)) return;
    const bool accepted = limiter_.submit(request, priority, now);
    emit_event(EngineEvent{.kind = EngineEventKind::LimiterAdmission,
                           .method = request.method,
                           .purpose = purpose_name(purpose),
                           .request_id = request.id,
                           .priority = priority,
                           .queue_depth = limiter_.queued_count(),
                           .accepted = accepted});
    if (!accepted) {
        quote_dirty_ = true;
        return;
    }
    QueuedRequest metadata{request.method, purpose_name(purpose), label, order_id,
                           std::move(instrument_name), identity};
    queued_order_requests_.emplace(request.id, metadata);
    if (!identity.empty()) in_flight_mutations_[identity] = request.id;
}
void Engine::pump(RateLimitTimePoint now) {
    if (stopped_ || !transport_->is_open()) return;
    if (state_ == LifecycleState::Live) {
        const auto ready = config_.basis_mode
                               ? basis_pair_ready()
                               : std::any_of(
                                     instruments_.begin(), instruments_.end(),
                                     [&](const auto& item) {
                                         return item.second.metadata.valid() &&
                                                item.second.metadata.active &&
                                                !item.second.metadata.expired(
                                                    std::chrono::system_clock::now()) &&
                                                item.second.book.synchronized();
                                     });
        if (!ready) {
            quoting_enabled_ = false;
            set_state(LifecycleState::Synchronizing);
        }
    }
    if (state_ == LifecycleState::Live && quoting_enabled_ && !config_.monitor_mode &&
        quote_dirty_) {
        quote_dirty_ = false;
        if (config_.basis_mode) reconcile_basis(now);
        else reconcile(now);
    }
    for (auto& request : limiter_.drain(now)) {
        const auto it = queued_order_requests_.find(request.id);
        const auto metadata = it == queued_order_requests_.end()
                                  ? QueuedRequest{request.method, "unknown", {}, {}, {}, {}}
                                  : it->second;
        if (it != queued_order_requests_.end()) queued_order_requests_.erase(it);
        const auto purpose = metadata.purpose == "cancel_order"
                                 ? RequestPurpose::CancelOrder
                                 : metadata.purpose == "edit_order"
                                       ? RequestPurpose::EditOrder
                                       : RequestPurpose::PlaceOrder;
        const bool cancel = purpose == RequestPurpose::CancelOrder;
        if (!cancel && (state_ != LifecycleState::Live || !quoting_enabled_ ||
                        config_.monitor_mode || stopped_)) {
            quote_dirty_ = true;
            if (!metadata.mutation_identity.empty()) {
                in_flight_mutations_.erase(metadata.mutation_identity);
            }
            continue;
        }
        pending_.emplace(request.id, PendingRequest{
                                         metadata.method, metadata.purpose,
                                         metadata.label, metadata.order_id,
                                         metadata.instrument_name,
                                         metadata.mutation_identity, generation_});
        transport_->send(request);
        emit_event(EngineEvent{.kind = EngineEventKind::OutboundRequest,
                               .method = metadata.method,
                               .purpose = metadata.purpose,
                               .request_id = request.id,
                               .accepted = true});
    }
}

void Engine::mark_quote_dirty() noexcept {
    quote_dirty_ = true;
}

QuotePlan Engine::make_plan(std::string_view instrument_name,
                            std::string* empty_reason) const {
    if (empty_reason != nullptr) empty_reason->clear();
    const auto fail = [empty_reason](std::string_view reason) {
        if (empty_reason != nullptr) *empty_reason = reason;
        return QuotePlan{};
    };
    if (state_ != LifecycleState::Live || !quoting_enabled_) return fail("not_live");
    if (config_.monitor_mode) return fail("monitor_mode");
    const auto it = instruments_.find(std::string(instrument_name));
    if (it == instruments_.end()) return fail("no_instrument");
    const auto& context = it->second;
    const auto now = context.last_market_time.time_since_epoch().count() == 0
                         ? std::chrono::system_clock::now()
                         : context.last_market_time;
    if (!context.metadata.valid()) return fail("invalid_instrument");
    if (!context.metadata.active) return fail("instrument_inactive");
    if (context.metadata.expired(now)) return fail("instrument_expired");
    if (!context.book.synchronized()) return fail("book_unsynchronized");
    auto bid = context.book.best_bid();
    auto ask = context.book.best_ask();
    if (config_.risk.minimum_available_equity_btc > 0.0 &&
        (!std::isfinite(trading_state_.account.available_equity_btc) ||
         trading_state_.account.available_equity_btc <
             config_.risk.minimum_available_equity_btc)) {
        return fail("insufficient_available_equity");
    }
    const auto valid_level = [](const BookLevel& level) {
        return std::isfinite(level.price_usd) && level.price_usd > 0.0 &&
               std::isfinite(level.amount_usd) && level.amount_usd > 0.0;
    };
    if (!bid || !ask) return fail("missing_bbo");
    if (!valid_level(*bid) || !valid_level(*ask) ||
        bid->price_usd >= ask->price_usd) return fail("invalid_bbo");
    const auto effective = effective_bbo(context.book, trading_state_.orders, instrument_name);
    if (!effective.bid || !effective.ask) return fail("missing_bbo");
    if (!valid_level(*effective.bid) || !valid_level(*effective.ask) ||
        effective.bid->price_usd >= effective.ask->price_usd) {
        return fail("invalid_bbo");
    }
    bid = effective.bid;
    ask = effective.ask;
    const EffectiveBbo* effective_input = &effective;
    const auto position = trading_state_.positions.find(std::string(instrument_name));
    const auto position_amount = position == trading_state_.positions.end()
                                     ? QuantityUsd{0.0}
                                     : position->second.amount_usd;
    if (!std::isfinite(trading_state_.account.equity_btc) ||
        trading_state_.account.equity_btc <= 0.0) return fail("invalid_equity");
    if (!std::isfinite(position_amount)) return fail("invalid_position");
    const auto reference_price = (bid->price_usd + ask->price_usd) / 2.0;
    if (!std::isfinite(reference_price) || reference_price <= 0.0) {
        return fail("invalid_reference");
    }
    const auto volatility = context.volatility.annualized_volatility();
    if (!std::isfinite(volatility) || volatility < 0.0) return fail("invalid_volatility");
    double anchor_volatility = 0.0;
    if (const auto anchor = instruments_.find("BTC-PERPETUAL");
        anchor != instruments_.end()) {
        anchor_volatility = anchor->second.volatility.annualized_volatility();
        if (!std::isfinite(anchor_volatility) || anchor_volatility < 0.0) {
            anchor_volatility = 0.0;
        }
    }
    const auto limits = expiry_decayed_inventory_limits(
        trading_state_.account.equity_btc, position_amount, reference_price,
        planner_.config().inventory, context.metadata.expiration, now);
    if (limits.bid_capacity_btc <= 0.0 && limits.ask_capacity_btc <= 0.0) {
        return fail("zero_inventory_capacity");
    }
    QuotePlanningInput input;
    input.instrument = &context.metadata;
    input.book = &context.book;
    input.effective_bbo = effective_input;
    input.bollinger_gate =
        config_.bollinger_enabled ? &context.bollinger_gate : nullptr;
    input.account_equity_btc = trading_state_.account.equity_btc;
    input.position_amount_usd = position_amount;
    input.reference_price_usd = reference_price;
    input.volatility_fraction = volatility;
    input.anchor_volatility_fraction = anchor_volatility;
    input.universe_size = std::max<std::size_t>(1, instruments_.size());
    input.now = now;
    input.monitor_mode = config_.monitor_mode;
    auto plan = planner_.plan(input);
    if (empty_reason != nullptr) *empty_reason = plan.empty() ? "planner_rejected" : "ready";
    return plan;
}

std::optional<std::string> Engine::basis_dated_instrument() const {
    const auto now = std::chrono::system_clock::now();
    const auto perp = config_.currency + "-PERPETUAL";
    const auto valid_dated = [&](const auto& item) {
        const auto& metadata = item.second.metadata;
        return item.first != perp && metadata.kind == InstrumentKind::Future &&
               (metadata.base_currency.empty()
                    ? item.first.starts_with(config_.currency + "-")
                    : metadata.base_currency == config_.currency) &&
               metadata.valid() && metadata.active && metadata.expiration != TimePoint{} &&
               !metadata.expired(now);
    };

    std::optional<std::string> fallback;
    const auto later_expiry = [&](const std::string& candidate,
                                  const std::string& current) {
        const auto& candidate_metadata = instruments_.at(candidate).metadata;
        const auto& current_metadata = instruments_.at(current).metadata;
        return candidate_metadata.expiration > current_metadata.expiration ||
               (candidate_metadata.expiration == current_metadata.expiration &&
                candidate > current);
    };

    const auto perp_it = instruments_.find(perp);
    std::optional<double> perp_bid;
    if (perp_it != instruments_.end()) {
        const auto& perp_context = perp_it->second;
        const auto& metadata = perp_context.metadata;
        if (metadata.valid() && metadata.active && !metadata.expired(now) &&
            perp_context.book.synchronized()) {
            if (const auto best_bid = perp_context.book.best_bid();
                best_bid && std::isfinite(best_bid->price_usd) &&
                best_bid->price_usd > 0.0) {
                const auto rounded_bid =
                    tick_size_floor(best_bid->price_usd, metadata.tick_size_usd);
                if (std::isfinite(rounded_bid) && rounded_bid > 0.0) {
                    perp_bid = rounded_bid;
                }
            }
        }
    }

    std::optional<std::string> selected;
    double selected_basis = -std::numeric_limits<double>::infinity();
    for (const auto& item : instruments_) {
        if (!valid_dated(item)) continue;
        if (!fallback || later_expiry(item.first, *fallback)) {
            fallback = item.first;
        }
        if (!perp_bid || !item.second.book.synchronized()) continue;
        const auto best_ask = item.second.book.best_ask();
        if (!best_ask || !std::isfinite(best_ask->price_usd) ||
            best_ask->price_usd <= 0.0) {
            continue;
        }
        const auto rounded_ask =
            tick_size_ceil(best_ask->price_usd, item.second.metadata.tick_size_usd);
        if (!std::isfinite(rounded_ask) || rounded_ask <= 0.0) continue;
        const auto quoted_basis = (rounded_ask - *perp_bid) / *perp_bid;
        if (!std::isfinite(quoted_basis) || quoted_basis <= 0.0 ||
            !std::isfinite(config_.basis_min_fraction) ||
            quoted_basis < config_.basis_min_fraction) {
            continue;
        }
        if (!selected || quoted_basis > selected_basis ||
            (quoted_basis == selected_basis && later_expiry(item.first, *selected))) {
            selected = item.first;
            selected_basis = quoted_basis;
        }
    }
    return selected ? selected : fallback;
}

bool Engine::basis_pair_ready() const {
    if (!config_.basis_mode) return false;
    const auto perp = config_.currency + "-PERPETUAL";
    const auto dated = basis_dated_instrument();
    if (!dated) return false;
    const auto perp_it = instruments_.find(perp);
    const auto dated_it = instruments_.find(*dated);
    return perp_it != instruments_.end() && dated_it != instruments_.end() &&
           perp_it->second.book.synchronized() && dated_it->second.book.synchronized();
}

std::optional<SpreadQuotePlan> Engine::make_basis_plan(
    std::string_view dated_instrument, std::string* empty_reason) const {
    if (empty_reason != nullptr) empty_reason->clear();
    const auto fail = [empty_reason](std::string_view reason)
        -> std::optional<SpreadQuotePlan> {
        if (empty_reason != nullptr) *empty_reason = reason;
        return std::nullopt;
    };
    if (state_ != LifecycleState::Live || !quoting_enabled_) return fail("not_live");
    if (config_.monitor_mode) return fail("monitor_mode");
    const auto perp_name = config_.currency + "-PERPETUAL";
    const auto perp_it = instruments_.find(perp_name);
    const auto dated_it = instruments_.find(std::string(dated_instrument));
    if (perp_it == instruments_.end() || dated_it == instruments_.end()) {
        return fail("no_instrument");
    }
    const auto& perp = perp_it->second;
    const auto& dated = dated_it->second;
    const auto now = std::chrono::system_clock::now();
    const auto valid_context = [&](const InstrumentContext& context) {
        return context.metadata.valid() && context.metadata.active &&
               !context.metadata.expired(now) && context.book.synchronized();
    };
    if (!valid_context(perp) || !valid_context(dated)) return fail("book_unsynchronized");
    if (config_.risk.minimum_available_equity_btc > 0.0 &&
        (!std::isfinite(trading_state_.account.available_equity_btc) ||
         trading_state_.account.available_equity_btc <
             config_.risk.minimum_available_equity_btc)) {
        return fail("insufficient_available_equity");
    }
    if (!std::isfinite(trading_state_.account.equity_btc) ||
        trading_state_.account.equity_btc <= 0.0) {
        return fail("invalid_equity");
    }
    const auto make_input = [&](const InstrumentContext& context,
                                std::string_view name) -> std::optional<QuotePlanningInput> {
        const auto bid = context.book.best_bid();
        const auto ask = context.book.best_ask();
        if (!bid || !ask || !std::isfinite(bid->price_usd) || bid->price_usd <= 0.0 ||
            !std::isfinite(ask->price_usd) || ask->price_usd <= 0.0 ||
            bid->price_usd >= ask->price_usd) {
            return std::nullopt;
        }
        const auto reference = (bid->price_usd + ask->price_usd) / 2.0;
        if (!std::isfinite(reference) || reference <= 0.0) return std::nullopt;
        const auto position = trading_state_.positions.find(std::string(name));
        const auto position_amount = position == trading_state_.positions.end()
                                         ? QuantityUsd{0.0}
                                         : position->second.amount_usd;
        if (!std::isfinite(position_amount)) return std::nullopt;
        const auto volatility = context.volatility.annualized_volatility();
        if (!std::isfinite(volatility) || volatility < 0.0) return std::nullopt;
        QuotePlanningInput input;
        input.instrument = &context.metadata;
        input.book = &context.book;
        input.account_equity_btc = trading_state_.account.equity_btc;
        input.position_amount_usd = position_amount;
        input.reference_price_usd = reference;
        input.volatility_fraction = volatility;
        input.universe_size = std::max<std::size_t>(1, instruments_.size());
        input.now = context.last_market_time.time_since_epoch().count() == 0
                        ? now
                        : context.last_market_time;
        input.monitor_mode = false;
        return input;
    };
    const auto dated_input = make_input(dated, dated_instrument);
    const auto perp_input = make_input(perp, perp_name);
    if (!dated_input || !perp_input) return fail("invalid_market");
    const auto plan = make_spread_quote_plan(
        *dated_input, *perp_input, config_.basis_min_fraction,
        config_.basis_max_delta_mismatch_btc);
    if (!plan) return fail("spread_rejected");
    if (empty_reason != nullptr) *empty_reason = "ready";
    return plan;
}

void Engine::reconcile_basis(RateLimitTimePoint now) {
    const auto dated_name = basis_dated_instrument();
    std::string empty_reason;
    std::optional<SpreadQuotePlan> plan;
    if (dated_name && basis_pair_ready() && !basis_pair_blocked_) {
        plan = make_basis_plan(*dated_name, &empty_reason);
    } else {
        empty_reason = basis_pair_blocked_ ? "pair_blocked" : "pair_not_ready";
    }
    const auto perp_name = config_.currency + "-PERPETUAL";
    emit_event(EngineEvent{.kind = EngineEventKind::QuotePlan,
                           .empty_reason = empty_reason,
                           .dated_instrument = dated_name.value_or(""),
                           .hedge_instrument = perp_name,
                           .bid_count = plan ? 1U : 0U,
                           .ask_count = plan ? 1U : 0U,
                           .accepted = plan.has_value(),
                           .price_usd = plan ? plan->dated.order.price_usd : 0.0,
                           .amount_usd = plan ? plan->dated.order.amount_usd : 0.0,
                           .hedge_price_usd = plan ? plan->perp.order.price_usd : 0.0,
                           .hedge_amount_usd = plan ? plan->perp.order.amount_usd : 0.0,
                           .basis_fraction = plan ? plan->basis_fraction : 0.0,
                           .delta_mismatch_btc = plan ? plan->delta_mismatch_btc : 0.0});

    const auto live = managed_orders();
    const auto perp_it = instruments_.find(perp_name);
    const auto dated_it =
        dated_name ? instruments_.find(*dated_name) : instruments_.end();
    const auto* perp_context = perp_it == instruments_.end() ? nullptr : &perp_it->second;
    const auto* dated_context = dated_it == instruments_.end() ? nullptr : &dated_it->second;
    const InstrumentContext fallback_context{};
    const auto matches = [](const ManagedOrderView& order, std::string_view instrument,
                            OrderSide side, double price, double amount,
                            std::string_view label) {
        return order.instrument_name == instrument && order.side == side &&
               order.price_usd == price && order.amount_usd == amount &&
               order.post_only && order.label == label &&
               (order.status == OrderStatus::Open ||
                order.status == OrderStatus::PartiallyFilled);
    };
    bool matching_hedge = false;
    bool matching_dated = false;
    if (plan && !dated_name->empty()) {
        for (const auto& order : live) {
            if (!is_managed_label(order.label)) continue;
            if (matches(order, perp_name, OrderSide::Buy, plan->perp.order.price_usd,
                        plan->perp.order.amount_usd, "basis-hedge")) {
                matching_hedge = true;
            }
            if (matches(order, *dated_name, OrderSide::Sell, plan->dated.order.price_usd,
                        plan->dated.order.amount_usd, "basis-dated")) {
                matching_dated = true;
            }
        }
    }
    for (const auto& order : live) {
        if (!is_managed_label(order.label)) continue;
        const bool keep_hedge = plan && basis_hedge_accepted_ && matching_hedge &&
                                order.label == "basis-hedge" &&
                                matches(order, perp_name, OrderSide::Buy,
                                        plan->perp.order.price_usd,
                                        plan->perp.order.amount_usd, "basis-hedge");
        const bool keep_dated = plan && basis_hedge_accepted_ && matching_dated &&
                                order.label == "basis-dated" &&
                                matches(order, *dated_name, OrderSide::Sell,
                                        plan->dated.order.price_usd,
                                        plan->dated.order.amount_usd, "basis-dated");
        if (keep_hedge || keep_dated) continue;
        ReconcileActionItem cancel{ReconcileAction::Cancel, order.instrument_name, order.side,
                                   order.order_id, order.label, order.price_usd,
                                   order.amount_usd, order.post_only};
        if (risk_allows_action(cancel)) {
            queue_order_request(
                make_request(
                    request_ids_, "private/cancel",
                    order_params(
                        cancel,
                        order.instrument_name == perp_name
                            ? (perp_context != nullptr ? *perp_context : fallback_context)
                            : dated_context != nullptr ? *dated_context : fallback_context)),
                RequestPriority::Cancel, RequestPurpose::CancelOrder, now,
                order.instrument_name);
        }
    }
    if (!plan || basis_pair_blocked_) return;
    if (!matching_hedge) basis_hedge_accepted_ = false;
    if (!basis_hedge_accepted_) {
        if (matching_hedge || basis_hedge_pending_) return;
        ReconcileActionItem hedge{ReconcileAction::Place, perp_name, OrderSide::Buy, {},
                                  "basis-hedge", plan->perp.order.price_usd,
                                  plan->perp.order.amount_usd, true};
        if (!risk_allows_action(hedge)) return;
        const auto params = order_params(hedge, *perp_context);
        if (params.empty()) return;
        queue_order_request(make_request(request_ids_, "private/buy", params),
                            RequestPriority::NewOrder, RequestPurpose::PlaceOrder, now,
                            perp_name);
        basis_hedge_pending_ =
            in_flight_mutations_.contains("place:" + perp_name + ":basis-hedge");
        return;
    }
    if (matching_dated) return;
    ReconcileActionItem dated{ReconcileAction::Place, *dated_name, OrderSide::Sell, {},
                              "basis-dated", plan->dated.order.price_usd,
                              plan->dated.order.amount_usd, true};
    if (!risk_allows_action(dated)) return;
    const auto params = order_params(dated, *dated_context);
    if (params.empty()) return;
    queue_order_request(make_request(request_ids_, "private/sell", params),
                        RequestPriority::NewOrder, RequestPurpose::PlaceOrder, now,
                        *dated_name);
}

std::vector<ManagedOrderView> Engine::managed_orders() const {
    std::vector<ManagedOrderView> result;
    result.reserve(trading_state_.orders.size());
    for (const auto& [id, order] : trading_state_.orders) {
        ManagedOrderView view;
        view.order_id = id;
        view.instrument_name = order.instrument_name;
        view.side = order.side;
        if (const auto label = order_labels_.find(id); label != order_labels_.end()) {
            view.label = label->second;
        }
        view.price_usd = order.price_usd;
        view.amount_usd = order.amount_usd;
        view.post_only = order.post_only;
        view.status = order.status;
        result.push_back(std::move(view));
    }
    return result;
}

Json Engine::order_params(const ReconcileActionItem& action,
                          const InstrumentContext& context) const {
    if (action.action == ReconcileAction::Cancel) {
        return Json{{"order_id", action.order_id}};
    }
    const auto amount = normalized_order_amount(action.amount_usd, &context.metadata);
    if (!amount) return Json::object();
    if (action.action == ReconcileAction::Edit) {
        return Json{{"order_id", action.order_id},
                    {"amount", *amount},
                    {"price", action.price_usd},
                    {"label", action.label},
                    {"post_only", true},
                    {"reject_post_only", false}};
    }
    return Json{{"instrument_name", action.instrument_name},
                {"amount", *amount},
                {"price", action.price_usd},
                {"type", "limit"},
                {"time_in_force", "good_til_cancelled"},
                {"label", action.label},
                {"post_only", true},
                {"reject_post_only", false}};
}

std::string Engine::mutation_identity(const ReconcileActionItem& action) {
    switch (action.action) {
        case ReconcileAction::Cancel:
            return "cancel:" + action.order_id;
        case ReconcileAction::Edit:
            return "edit:" + action.order_id;
        case ReconcileAction::Place:
            return "place:" + action.instrument_name + ":" + action.label;
    }
    return {};
}

bool Engine::risk_allows_action(const ReconcileActionItem& action) const {
    if (action.action == ReconcileAction::Cancel) return true;
    const auto& risk = config_.risk;
    if (risk.minimum_available_equity_btc > 0.0 &&
        (!std::isfinite(trading_state_.account.available_equity_btc) ||
         trading_state_.account.available_equity_btc < risk.minimum_available_equity_btc)) {
        return false;
    }
    std::size_t working = 0;
    double signed_delta = 0.0;
    double notional = 0.0;
    for (const auto& [id, order] : trading_state_.orders) {
        if (order.status != OrderStatus::Open &&
            order.status != OrderStatus::PartiallyFilled) continue;
        ++working;
        const auto sign = order.side == OrderSide::Buy ? 1.0 : -1.0;
        signed_delta += sign * order.amount_usd;
        notional += std::abs(order.amount_usd);
        if (action.action == ReconcileAction::Edit && id == action.order_id) {
            signed_delta -= sign * order.amount_usd;
            notional -= std::abs(order.amount_usd);
        }
    }
    for (const auto& [name, position] : trading_state_.positions) {
        (void)name;
        signed_delta += position.amount_usd;
        notional += std::abs(position.amount_usd);
    }
    if (action.action == ReconcileAction::Place && risk.max_working_orders > 0 &&
        working >= risk.max_working_orders) return false;
    const auto sign = action.side == OrderSide::Buy ? 1.0 : -1.0;
    signed_delta += sign * action.amount_usd;
    notional += std::abs(action.amount_usd);
    if (risk.max_signed_delta_usd > 0.0 &&
        (!std::isfinite(signed_delta) ||
         std::abs(signed_delta) > risk.max_signed_delta_usd)) return false;
    if (risk.max_notional_usd > 0.0 &&
        (!std::isfinite(notional) || notional > risk.max_notional_usd)) return false;
    return true;
}

void Engine::reconcile(RateLimitTimePoint now) {
    const auto live = managed_orders();
    for (const auto& [instrument_name, context] : instruments_) {
        std::string empty_reason;
        const auto plan = make_plan(instrument_name, &empty_reason);
        emit_event(EngineEvent{.kind = EngineEventKind::QuotePlan,
                               .empty_reason = std::move(empty_reason),
                               .bid_count = plan.bids.size(),
                               .ask_count = plan.asks.size(),
                               .accepted = !plan.bids.empty() || !plan.asks.empty()});
        auto actions = reconcile_orders(live, instrument_name, plan, reconciler_config_);
        if (plan.empty() && empty_reason == "insufficient_available_equity") {
            for (const auto& order : live) {
                if (order.instrument_name != instrument_name ||
                    (order.status != OrderStatus::Open &&
                     order.status != OrderStatus::PartiallyFilled)) {
                    continue;
                }
                actions.push_back(ReconcileActionItem{
                    ReconcileAction::Cancel, order.instrument_name, order.side,
                    order.order_id, order.label, order.price_usd, order.amount_usd,
                    order.post_only});
            }
        }
        for (const auto& action : actions) {
            if (!risk_allows_action(action)) continue;
            const auto identity = mutation_identity(action);
            if (!identity.empty() && in_flight_mutations_.contains(identity)) continue;
            std::string method;
            RequestPurpose purpose;
            RequestPriority priority;
            switch (action.action) {
                case ReconcileAction::Cancel:
                    method = "private/cancel";
                    purpose = RequestPurpose::CancelOrder;
                    priority = RequestPriority::Cancel;
                    break;
                case ReconcileAction::Edit:
                    method = "private/edit";
                    purpose = RequestPurpose::EditOrder;
                    priority = RequestPriority::Edit;
                    break;
                case ReconcileAction::Place:
                    method = action.side == OrderSide::Buy ? "private/buy" : "private/sell";
                    purpose = RequestPurpose::PlaceOrder;
                    priority = RequestPriority::NewOrder;
                    break;
            }
            const auto params = order_params(action, context);
            if (action.action != ReconcileAction::Cancel && params.empty()) continue;
            queue_order_request(make_request(request_ids_, std::move(method), params),
                                priority, purpose, now, instrument_name);
        }
    }
}


void Engine::begin_authentication() {
    set_state(LifecycleState::Authenticating);
    Json params = Json{{"grant_type", "client_credentials"}};
    // Empty credentials are deliberately not substituted from command-line arguments.
    // This request will fail safely, while monitor mode never sends orders.
    if (!config_.credentials.client_id.empty()) {
        params["client_id"] = config_.credentials.client_id;
    }
    if (!config_.credentials.client_secret.empty()) {
        params["client_secret"] = config_.credentials.client_secret;
    }
    send_request(RequestPurpose::Authenticate, "public/auth", std::move(params));
}

void Engine::begin_synchronization() {
    set_state(LifecycleState::Synchronizing);
    send_request(RequestPurpose::Heartbeat, "public/set_heartbeat",
                 Json{{"interval", config_.heartbeat_interval.count()}});
    send_request(RequestPurpose::Instruments, "public/get_instruments",
                 Json{{"currency", config_.currency}, {"kind", "future"}, {"expired", false}});
    send_request(RequestPurpose::Positions, "private/get_positions",
                 Json{{"currency", config_.currency}, {"kind", "future"}});
    send_request(RequestPurpose::Account, "private/get_account_summary",
                 Json{{"currency", config_.currency}});
    send_request(RequestPurpose::Orders, "private/get_open_orders_by_currency",
                 Json{{"currency", config_.currency}, {"kind", "future"}});
    send_request(RequestPurpose::CancelOnDisconnect, "private/enable_cancel_on_disconnect",
                 Json{{"scope", "connection"}});
    send_request(RequestPurpose::PrivateSubscription, "private/subscribe",
                 Json{{"channels", Json::array({"user.orders." + config_.currency + ".raw",
                                                "user.portfolio." + config_.currency})}});
}

void Engine::on_text(std::string frame) {
    if (stopped_) return;
    const auto incoming = parse_incoming(frame);
    if (!incoming) {
        disconnect();
        return;
    }
    std::visit([this](const auto& message) {
        using T = std::decay_t<decltype(message)>;
        if constexpr (std::is_same_v<T, JsonRpcResponse>) {
            handle_response(message);
        } else {
            handle_notification(message);
        }
    }, *incoming);
}

void Engine::handle_response(const JsonRpcResponse& response) {
    if (stopped_) return;
    const auto it = pending_.find(response.id);
    if (it == pending_.end()) return;
    const auto metadata = it->second;
    pending_.erase(it);
    if (metadata.generation != generation_) return;
    if (!metadata.mutation_identity.empty()) {
        if (const auto mutation = in_flight_mutations_.find(metadata.mutation_identity);
            mutation != in_flight_mutations_.end() && mutation->second == response.id) {
            in_flight_mutations_.erase(mutation);
        }
    }
    const auto purpose = metadata.purpose;
    RequestPurpose purpose_value = RequestPurpose::TestRequest;
    if (purpose == "authenticate") purpose_value = RequestPurpose::Authenticate;
    else if (purpose == "heartbeat") purpose_value = RequestPurpose::Heartbeat;
    else if (purpose == "instruments") purpose_value = RequestPurpose::Instruments;
    else if (purpose == "positions") purpose_value = RequestPurpose::Positions;
    else if (purpose == "account") purpose_value = RequestPurpose::Account;
    else if (purpose == "orders") purpose_value = RequestPurpose::Orders;
    else if (purpose == "cancel_on_disconnect") purpose_value = RequestPurpose::CancelOnDisconnect;
    else if (purpose == "public_subscription") purpose_value = RequestPurpose::PublicSubscription;
    else if (purpose == "private_subscription") purpose_value = RequestPurpose::PrivateSubscription;
    else if (purpose == "cancel_order") purpose_value = RequestPurpose::CancelOrder;
    else if (purpose == "edit_order") purpose_value = RequestPurpose::EditOrder;
    else if (purpose == "place_order") purpose_value = RequestPurpose::PlaceOrder;
    const bool basis_hedge_response =
        purpose_value == RequestPurpose::PlaceOrder && metadata.label == "basis-hedge";
    if (basis_hedge_response) basis_hedge_pending_ = false;

    if (purpose_value == RequestPurpose::PublicSubscription &&
        !metadata.instrument_name.empty()) {
        if (const auto book = instruments_.find(metadata.instrument_name);
            book != instruments_.end()) {
            book->second.book_resync_in_flight = false;
        }
    }
    if (is_trading_purpose(purpose_value)) {
        EngineEvent event{.kind = EngineEventKind::TradingResponse,
                          .method = metadata.method,
                          .purpose = metadata.purpose,
                          .request_id = response.id,
                          .accepted = !response.error.has_value()};
        const bool order_response = purpose_value == RequestPurpose::EditOrder ||
                                     purpose_value == RequestPurpose::PlaceOrder;
        if (order_response) {
            event.instrument_name = metadata.instrument_name;
            if (metadata.label == "basis-hedge" || metadata.label == "basis-dated") {
                event.label = metadata.label;
            }
        }
        if (response.error) {
            event.exchange_code = response.error->code;
            event.error_message = response.error->message;
            if (basis_hedge_response) {
                basis_hedge_accepted_ = false;
                basis_pair_blocked_ = true;
            }
        } else {
            const auto result = response.result.value_or(Json::object());
            if ((purpose_value == RequestPurpose::EditOrder ||
                 purpose_value == RequestPurpose::PlaceOrder) &&
                result.is_object() && result.contains("order") &&
                result["order"].is_object()) {
                const auto& order = result["order"];
                event.order_id = string_or(order, "order_id");
                const auto order_instrument = string_or(order, "instrument_name");
                if (!order_instrument.empty()) event.instrument_name = order_instrument;
                event.direction = string_or(order, "direction");
                event.order_state = string_or(order, "order_state");
                event.price_usd = number_or(order, "price");
                event.amount_usd = number_or(order, "amount");
                event.filled_amount_usd = number_or(order, "filled_amount");
                const auto response_label = string_or(order, "label");
                if (is_managed_label(response_label)) event.label = response_label;
                else if (is_managed_label(metadata.label)) event.label = metadata.label;
            }
            if (purpose_value == RequestPurpose::CancelOrder && !metadata.order_id.empty()) {
                event.order_id = metadata.order_id;
                if (auto order = trading_state_.orders.find(metadata.order_id);
                    order != trading_state_.orders.end()) {
                    order->second.status = OrderStatus::Cancelled;
                }
            }
            if (basis_hedge_response) {
                const auto order =
                    result.is_object() && result.contains("order") &&
                            result["order"].is_object()
                        ? &result["order"]
                        : static_cast<const Json*>(nullptr);
                const auto status =
                    order != nullptr ? parse_order_status(string_or(*order, "order_state"))
                                     : OrderStatus::Unknown;
                const auto id = order != nullptr ? string_or(*order, "order_id") : std::string{};
                if (!id.empty() && (status == OrderStatus::Open ||
                                    status == OrderStatus::PartiallyFilled)) {
                    apply_trading_order(result, metadata);
                    basis_hedge_accepted_ = true;
                } else {
                    basis_hedge_accepted_ = false;
                    event.accepted = false;
                    basis_pair_blocked_ = true;
                }
            } else {
                apply_trading_order(result, metadata);
            }
        }
        // Every exchange response is authoritative: permit one deterministic retry.
        mark_quote_dirty();
        emit_event(std::move(event));
    }

    if (response.error) {
        if (!is_trading_purpose(purpose_value) &&
            !(purpose_value == RequestPurpose::PublicSubscription &&
              !metadata.instrument_name.empty())) {
            disconnect();
        } else if (purpose_value == RequestPurpose::PublicSubscription &&
                   !metadata.instrument_name.empty()) {
            mark_quote_dirty();
        }
        return;
    }
    const Json result = response.result.value_or(Json::object());
    switch (purpose_value) {
        case RequestPurpose::Authenticate: begin_synchronization(); break;
        case RequestPurpose::Instruments: handle_instruments(result); break;
        case RequestPurpose::Positions: handle_positions(result); break;
        case RequestPurpose::Account: handle_account(result); break;
        case RequestPurpose::Orders: handle_orders(result); break;
        case RequestPurpose::Heartbeat:
        case RequestPurpose::CancelOnDisconnect:
        case RequestPurpose::PublicSubscription:
        case RequestPurpose::PrivateSubscription:
        case RequestPurpose::TestRequest:
        case RequestPurpose::CancelOrder:
        case RequestPurpose::EditOrder:
        case RequestPurpose::PlaceOrder:
            break;
    }
    maybe_mark_live();
}

void Engine::handle_notification(const JsonRpcNotification& notification) {
    if (stopped_) return;
    if (notification.method == "heartbeat") {
        handle_heartbeat(notification.params);
    } else if (notification.method == "subscription") {
        handle_subscription(notification.params);
    }
}

void Engine::handle_heartbeat(const Json& params) {
    if (!params.is_object() || string_or(params, "type") != "test_request") return;
    send_request(RequestPurpose::TestRequest, "public/test");
}

void Engine::handle_subscription(const Json& params) {
    if (!params.is_object()) return;
    const auto channel = string_or(params, "channel");
    if (!params.contains("data")) return;
    const auto& data = params["data"];
    if (channel.starts_with("book.")) {
        const auto suffix = std::string_view(channel).substr(5);
        const auto end = suffix.rfind(".raw");
        if (end == std::string_view::npos || end == 0) return;
        handle_book(suffix.substr(0, end), data);
    } else if (channel.starts_with("user.orders.")) {
        if (data.is_array()) {
            handle_orders(data);
        } else if (data.is_object()) {
            const auto id = string_or(data, "order_id");
            if (!id.empty()) {
                const auto status = parse_order_status(string_or(data, "order_state"));
                auto existing = trading_state_.orders.find(id);
                if (existing == trading_state_.orders.end() &&
                    is_terminal_order_status(status)) {
                    return;
                }
                if (existing == trading_state_.orders.end()) {
                    existing = trading_state_.orders.emplace(id, OrderState{}).first;
                }
                existing->second.order_id = id;
                update_order(existing->second, data);
                if (const auto label = string_or(data, "label"); !label.empty()) {
                    order_labels_[id] = label;
                }
                const auto label_it = order_labels_.find(id);
                const auto label = label_it == order_labels_.end() ? std::string{} : label_it->second;
                const auto order_state = string_or(data, "order_state");
                const bool terminal_or_filled =
                    order_state == "partially_filled" || order_state == "partially-filled" ||
                    order_state == "partiallyfilled" || order_state == "partial" ||
                    order_state == "filled" || order_state == "cancelled" ||
                    order_state == "canceled" || order_state == "rejected" ||
                    order_state == "expired" || order_state == "invalidated";
                if ((label == "basis-hedge" || label == "basis-dated") && terminal_or_filled) {
                    emit_event(EngineEvent{
                        .kind = EngineEventKind::TradingResponse,
                        .purpose = "order_update",
                        .accepted = true,
                        .instrument_name = existing->second.instrument_name,
                        .direction = existing->second.side == OrderSide::Buy ? "buy" : "sell",
                        .order_state = order_state,
                        .price_usd = existing->second.price_usd,
                        .amount_usd = existing->second.amount_usd,
                        .filled_amount_usd = existing->second.filled_amount_usd,
                        .label = label});
                }
                mark_quote_dirty();
            }
        }
    } else if (channel.starts_with("user.portfolio.")) {
        if (data.is_array()) {
            handle_positions(data);
        } else if (data.is_object()) {
            if (has_number(data, "equity") || has_number(data, "equity_btc") ||
                has_number(data, "available_funds")) {
                handle_account(data);
            }
            PositionState position;
            position.instrument_name = string_or(data, "instrument_name");
            position.amount_usd = number_or(data, "size");
            position.average_price_usd = number_or(data, "average_price");
            position.mark_price_usd = number_or(data, "mark_price");
            if (!position.instrument_name.empty()) {
                trading_state_.positions[position.instrument_name] = std::move(position);
                mark_quote_dirty();
            }
        }
    }
}
void Engine::handle_instruments(const Json& result) {
    if (!result.is_array()) return;
    reset_basis_pair_state();
    instruments_synchronized_ = true;
    instruments_.clear();
    instrument_.reset();
    const auto now = std::chrono::system_clock::now();
    Json channels = Json::array();
    for (const auto& value : result) {
        if (!value.is_object()) continue;
        const auto name = string_or(value, "instrument_name");
        if (name.empty() || (!config_.all_futures && !config_.basis_mode &&
                             name != config_.instrument)) {
            continue;
        }
        InstrumentMetadata metadata;
        metadata.min_trade_amount_usd =
            number_or(value, "min_trade_amount_usd",
                      number_or(value, "min_trade_amount",
                                number_or(value, "min_amount")));
        metadata.lot_size_usd =
            number_or(value, "lot_size_usd",
                      number_or(value, "lot_size",
                                number_or(value, "amount_step")));
        metadata.settlement_currency = string_or(value, "settlement_currency");
        metadata.settlement_type = string_or(value, "settlement_type");
        metadata.instrument_name = name;
        const auto kind = string_or(value, "kind");
        if (kind == "future") metadata.kind = InstrumentKind::Future;
        else if (kind == "spot") metadata.kind = InstrumentKind::Spot;
        else if (kind == "option") metadata.kind = InstrumentKind::Option;
        metadata.base_currency = string_or(value, "base_currency");
        metadata.quote_currency = string_or(value, "quote_currency");
        metadata.tick_size_usd = number_or(value, "tick_size");
        metadata.contract_size_usd = number_or(value, "contract_size");
        if (const auto expiration = parse_expiration(value)) metadata.expiration = *expiration;
        metadata.active = bool_or(value, "is_active", true);
        if (!metadata.valid()) continue;
        if (config_.all_futures &&
            (metadata.kind != InstrumentKind::Future || !metadata.active ||
             metadata.expired(now))) {
            continue;
        }
        instruments_.try_emplace(name, InstrumentContext{std::move(metadata)});
    }
    if (const auto it = instruments_.find(config_.instrument); it != instruments_.end()) {
        instrument_ = it->second.metadata;
    }
    for (const auto& [name, context] : instruments_) {
        (void)context;
        channels.push_back("book." + name + ".raw");
    }
    emit_event(EngineEvent{.kind = EngineEventKind::Synchronization,
                           .purpose = "instruments",
                           .accepted = true});
    if (!channels.empty()) {
        send_request(RequestPurpose::PublicSubscription, "public/subscribe",
                     Json{{"channels", std::move(channels)}});
    }
}

void Engine::handle_positions(const Json& result) {
    if (!result.is_array()) return;
    positions_synchronized_ = true;
    trading_state_.positions.clear();
    emit_event(EngineEvent{.kind = EngineEventKind::Synchronization,
                           .purpose = "positions",
                           .accepted = true});
    for (const auto& value : result) {
        if (!value.is_object()) continue;
        PositionState position;
        position.instrument_name = string_or(value, "instrument_name");
        position.amount_usd = number_or(value, "size");
        position.average_price_usd = number_or(value, "average_price");
        position.mark_price_usd = number_or(value, "mark_price");
        if (!position.instrument_name.empty()) {
            trading_state_.positions[position.instrument_name] = std::move(position);
        }
    }
    mark_quote_dirty();
}

void Engine::handle_account(const Json& result) {
    if (!result.is_object()) return;
    auto& account = trading_state_.account;
    account.equity_btc = number_or(result, "equity_btc",
                                   number_or(result, "equity", account.equity_btc));
    account.equity_usd = number_or(result, "equity_usd", account.equity_usd);
    account.available_equity_btc =
        number_or(result, "available_equity_btc",
                  number_or(result, "available_funds", account.available_equity_btc));
    account.available_equity_usd =
        number_or(result, "available_equity_usd",
                  number_or(result, "available_funds_usd", account.available_equity_usd));
    if (const auto effective = conservative_rate_limit(
            result, config_.rate_limit, config_.rate_limit_safety_fraction)) {
        limiter_.reconfigure(*effective, RateLimitClock::now());
    }
    account_synchronized_ = true;
    emit_event(EngineEvent{.kind = EngineEventKind::Synchronization,
                           .purpose = "account",
                           .accepted = true});
    mark_quote_dirty();
}

void Engine::handle_orders(const Json& result) {
    if (!result.is_array()) return;
    orders_synchronized_ = true;
    trading_state_.orders.clear();
    emit_event(EngineEvent{.kind = EngineEventKind::Synchronization,
                           .purpose = "orders",
                           .accepted = true});
    order_labels_.clear();
    for (const auto& value : result) {
        const auto id = string_or(value, "order_id");
        if (id.empty()) continue;
        OrderState order;
        order.order_id = id;
        update_order(order, value);
        if (is_terminal_order_status(order.status)) continue;
        trading_state_.orders[id] = std::move(order);
        if (const auto label = string_or(value, "label"); !label.empty()) {
            order_labels_[id] = label;
        }
    }
    mark_quote_dirty();
}

void Engine::request_book_resync(std::string_view instrument_name) {
    if (stopped_ || !transport_->is_open()) return;
    const auto it = instruments_.find(std::string(instrument_name));
    if (it == instruments_.end() || it->second.book_resync_in_flight) return;
    it->second.book_resync_in_flight = true;
    send_request(RequestPurpose::PublicSubscription,
                 "public/subscribe",
                 Json{{"channels", Json::array(
                                  {"book." + std::string(instrument_name) + ".raw"})}},
                 std::string(instrument_name));
}

void Engine::handle_book(std::string_view instrument_name, const Json& data) {
    const auto it = instruments_.find(std::string(instrument_name));
    if (it == instruments_.end()) return;
    auto& context = it->second;
    const auto invalidate = [&] {
        if (config_.basis_mode) reset_basis_pair_state();
        context.book.clear();
        if (config_.bollinger_enabled) context.bollinger_gate.clear();
        if (instrument_name == config_.instrument) book_.clear();
        request_book_resync(instrument_name);
        mark_quote_dirty();
        if (state_ == LifecycleState::Live) {
            const auto any_ready = config_.basis_mode
                                       ? basis_pair_ready()
                                       : std::any_of(
                                             instruments_.begin(), instruments_.end(),
                                             [](const auto& item) {
                                                 return item.second.book.synchronized();
                                             });
            if (!any_ready) {
                quoting_enabled_ = false;
                set_state(LifecycleState::Synchronizing);
            }
        }
        maybe_mark_live();
    };
    if (!data.is_object() || !has_number(data, "change_id")) {
        invalidate();
        return;
    }
    const auto change_id = data["change_id"].get<ChangeId>();
    const auto type = string_or(data, "type");
    bool applied = false;
    bool malformed = false;
    if (type == "snapshot" ||
        (type.empty() && (data.contains("bids") || data.contains("asks")))) {
        BookSnapshot snapshot;
        snapshot.change_id = change_id;
        if (!data.contains("bids") || !data["bids"].is_array() ||
            !data.contains("asks") || !data["asks"].is_array()) {
            malformed = true;
        } else {
            for (const auto& value : data["bids"]) {
                if (const auto level = parse_level(value)) snapshot.bids.push_back(*level);
                else malformed = true;
            }
            for (const auto& value : data["asks"]) {
                if (const auto level = parse_level(value)) snapshot.asks.push_back(*level);
                else malformed = true;
            }
        }
        applied = !malformed && context.book.apply_snapshot(snapshot);
    } else if (type == "change" || data.contains("changes")) {
        BookChange change;
        change.change_id = change_id;
        if (!has_number(data, "prev_change_id")) {
            malformed = true;
        } else {
            const auto& previous = data["prev_change_id"];
            if (previous.is_number_unsigned()) change.prev_change_id = previous.get<ChangeId>();
            else if (previous.is_number_integer() && previous.get<std::int64_t>() >= 0) {
                change.prev_change_id = static_cast<ChangeId>(previous.get<std::int64_t>());
            } else {
                malformed = true;
            }
            const auto parse_side = [&](const Json& values, BookSide side) {
                if (!values.is_array()) {
                    malformed = true;
                    return;
                }
                for (const auto& value : values) {
                    if (!value.is_array() || value.size() < 3 || !value[0].is_string() ||
                        !value[1].is_number() || !value[2].is_number()) {
                        malformed = true;
                        continue;
                    }
                    const auto action = value[0].get<std::string>();
                    if (action != "new" && action != "change" && action != "delete") {
                        malformed = true;
                        continue;
                    }
                    change.changes.push_back({side, value[1].get<double>(),
                                              action == "delete" ? 0.0
                                                                 : value[2].get<double>()});
                }
            };
            if (data.contains("changes")) {
                if (!data["changes"].is_array()) {
                    malformed = true;
                } else {
                    for (const auto& value : data["changes"]) {
                        if (!value.is_array() || value.size() < 3 || !value[0].is_string()) {
                            malformed = true;
                            continue;
                        }
                        std::string side;
                        std::size_t price_index = 1;
                        std::size_t amount_index = 2;
                        const auto first = value[0].get<std::string>();
                        if (first == "new" || first == "change" || first == "delete") {
                            if (value.size() < 4 || !value[1].is_string()) {
                                malformed = true;
                                continue;
                            }
                            side = value[1].get<std::string>();
                            price_index = 2;
                            amount_index = 3;
                        } else {
                            side = first;
                        }
                        if (!value[price_index].is_number() ||
                            !value[amount_index].is_number()) {
                            malformed = true;
                            continue;
                        }
                        const auto price = value[price_index].get<double>();
                        const auto amount = value[amount_index].get<double>();
                        if (side == "sell" || side == "ask") {
                            change.changes.push_back({BookSide::Ask, price, amount});
                        } else if (side == "buy" || side == "bid") {
                            change.changes.push_back({BookSide::Bid, price, amount});
                        } else {
                            malformed = true;
                        }
                    }
                }
            } else if (data.contains("bids") || data.contains("asks")) {
                parse_side(data["bids"], BookSide::Bid);
                parse_side(data["asks"], BookSide::Ask);
            } else {
                malformed = true;
            }
        }
        applied = !malformed && context.book.apply_change(change);
    }
    if (!applied) {
        invalidate();
        return;
    }
    if (context.book.synchronized()) {
        context.last_market_time = std::chrono::system_clock::now();
        if (const auto bid = context.book.best_bid(), ask = context.book.best_ask();
            bid && ask && std::isfinite(bid->price_usd) && bid->price_usd > 0.0 &&
            std::isfinite(ask->price_usd) && ask->price_usd > 0.0) {
            const auto midpoint = (bid->price_usd + ask->price_usd) / 2.0;
            if (std::isfinite(midpoint) && midpoint > 0.0) {
                context.volatility.add_observation(midpoint, context.last_market_time);
                context.last_reference_price_usd = midpoint;
            }
        }
        if (config_.bollinger_enabled) {
            const auto effective =
                effective_bbo(context.book, trading_state_.orders, instrument_name);
            if (effective.bid && std::isfinite(effective.bid->price_usd) &&
                effective.bid->price_usd > 0.0) {
                (void)context.bollinger_gate.update(effective.bid->price_usd);
            }
        }
        if (instrument_name == config_.instrument) {
            book_ = context.book;
            volatility_ = context.volatility;
            last_reference_price_usd_ = context.last_reference_price_usd;
            instrument_ = context.metadata;
        }
        mark_quote_dirty();
        emit_event(EngineEvent{.kind = EngineEventKind::Synchronization,
                               .purpose = "book",
                               .accepted = true});
    }
    maybe_mark_live();
}

void Engine::maybe_mark_live() {
    if (state_ != LifecycleState::Synchronizing || !instruments_synchronized_ ||
        !positions_synchronized_ || !account_synchronized_ || !orders_synchronized_) {
        return;
    }
    const auto any_ready = config_.basis_mode
                               ? basis_pair_ready()
                               : std::any_of(
                                     instruments_.begin(), instruments_.end(),
                                     [](const auto& item) {
                                         return item.second.metadata.valid() &&
                                                item.second.metadata.active &&
                                                !item.second.metadata.expired(
                                                    std::chrono::system_clock::now()) &&
                                                item.second.book.synchronized();
                                     });
    if (!any_ready) return;
    if (!instrument_ && instruments_.contains(config_.instrument)) {
        instrument_ = instruments_.at(config_.instrument).metadata;
    }
    set_state(LifecycleState::Live);
    quoting_enabled_ = !config_.monitor_mode;
    mark_quote_dirty();
}

bool Engine::synchronized() const noexcept {
    if (state_ != LifecycleState::Live || !instruments_synchronized_ ||
        !positions_synchronized_ || !account_synchronized_ || !orders_synchronized_) {
        return false;
    }
    if (config_.basis_mode) return basis_pair_ready();
    return std::any_of(instruments_.begin(), instruments_.end(), [](const auto& item) {
        return item.second.metadata.valid() && item.second.book.synchronized();
    });
}

}  // namespace deribit
