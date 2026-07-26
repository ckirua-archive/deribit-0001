#include "deribit/engine.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/steady_timer.hpp>

#include <array>
#include <iostream>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <cerrno>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <unistd.h>

namespace {

constexpr unsigned kMaxOutputLimit = 10'000;
constexpr unsigned kMaxShutdownGraceSeconds = 300;
constexpr std::size_t kCriticalLineLimit = 256;

enum class OutputClass : std::size_t {
    Synchronization = 0,
    QuotePlan,
    LimiterAdmission,
    OutboundRequest,
    Other,
    Count,
};

class BoundedOutput final {
public:
    explicit BoundedOutput(std::size_t low_priority_limit)
        : low_priority_limit_(low_priority_limit) {
        // A full pipe must never stall the event loop. If stdout cannot be
        // switched to non-blocking mode, disable it rather than risking a
        // blocking write on the engine's callback path.
        original_flags_ = ::fcntl(STDOUT_FILENO, F_GETFL, 0);
        if (original_flags_ < 0 ||
            ::fcntl(STDOUT_FILENO, F_SETFL, original_flags_ | O_NONBLOCK) < 0) {
            enabled_ = false;
        } else {
            nonblocking_set_ = true;
        }
        std::signal(SIGPIPE, SIG_IGN);
    }

    ~BoundedOutput() {
        if (nonblocking_set_ && original_flags_ >= 0) {
            (void)::fcntl(STDOUT_FILENO, F_SETFL, original_flags_);
        }
    }

    void critical(std::string line) noexcept {
        if (critical_lines_ >= kCriticalLineLimit) {
            ++critical_dropped_;
            return;
        }
        ++critical_lines_;
        write_line(line);
    }

    void low(OutputClass category, std::string line) noexcept {
        if (low_lines_ >= low_priority_limit_) {
            ++dropped_[static_cast<std::size_t>(category)];
            return;
        }
        ++low_lines_;
        write_line(line);
    }

    void summary() noexcept {
        try {
            std::uint64_t dropped = critical_dropped_;
            for (const auto count : dropped_) dropped += count;
            if (dropped == 0) return;

            constexpr std::array<std::string_view,
                                 static_cast<std::size_t>(OutputClass::Count)>
                names{"synchronization", "quote_plan", "limiter", "outbound", "other"};
            std::string line = "observability_summary dropped=" + std::to_string(dropped);
            if (critical_dropped_ != 0) {
                line += " critical=" + std::to_string(critical_dropped_);
            }
            for (std::size_t index = 0; index < dropped_.size(); ++index) {
                if (dropped_[index] != 0) {
                    line += " " + std::string(names[index]) + "=" +
                            std::to_string(dropped_[index]);
                }
            }
            write_line(line);
        } catch (...) {
        }
    }

private:
    void write_line(const std::string& line) noexcept {
        if (!enabled_) return;
        try {
            std::string payload = line;
            payload.push_back('\n');
            // A single non-blocking write is intentional: retrying on EAGAIN
            // would turn output pressure back into engine pressure.
            const auto written = ::write(STDOUT_FILENO, payload.data(), payload.size());
            if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                enabled_ = false;
            }
        } catch (...) {
            enabled_ = false;
        }
    }

    std::size_t low_priority_limit_;
    std::size_t low_lines_{0};
    std::size_t critical_lines_{0};
    std::uint64_t critical_dropped_{0};
    std::array<std::uint64_t, static_cast<std::size_t>(OutputClass::Count)> dropped_{};
    int original_flags_{-1};
    bool enabled_{true};
    bool nonblocking_set_{false};
};
class BasisObservationSink final {
public:
    BasisObservationSink(std::string path, std::string asset)
        : asset_(bounded(asset, 32)) {
        if (path.empty()) return;
        try {
            stream_.open(path, std::ios::out | std::ios::app);
            enabled_ = stream_.is_open();
        } catch (...) {
            enabled_ = false;
        }
    }

    void write(const deribit::EngineEvent& event) noexcept {
        if (!enabled_) return;
        try {
            const auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            if (event.kind == deribit::EngineEventKind::QuotePlan &&
                !event.hedge_instrument.empty()) {
                nlohmann::json observation{
                    {"schema", "basis_observation_v1"},
                    {"timestamp_ms", timestamp},
                    {"asset", asset_},
                    {"dated_instrument", bounded(event.dated_instrument, 64)},
                    {"perp_instrument", bounded(event.hedge_instrument, 64)},
                    {"accepted", event.accepted},
                    {"empty_reason", bounded(event.empty_reason, 128)},
                    {"basis_fraction", bounded_number(event.basis_fraction)},
                    {"delta_mismatch_btc", bounded_number(event.delta_mismatch_btc)},
                    {"dated_price_usd", bounded_number(event.price_usd)},
                    {"dated_amount_usd", bounded_number(event.amount_usd)},
                    {"perp_price_usd", bounded_number(event.hedge_price_usd)},
                    {"perp_amount_usd", bounded_number(event.hedge_amount_usd)}};
                const auto line = observation.dump();
                if (line.size() > 4096) {
                    enabled_ = false;
                    return;
                }
                stream_ << line << '\n';
                stream_.flush();
                if (!stream_) enabled_ = false;
                return;
            }
            if (event.kind != deribit::EngineEventKind::TradingResponse ||
                (event.label != "basis-hedge" && event.label != "basis-dated")) {
                return;
            }
            nlohmann::json outcome{
                {"schema", "basis_order_outcome_v1"},
                {"timestamp_ms", timestamp},
                {"asset", asset_},
                {"instrument", bounded(event.instrument_name, 64)},
                {"dated_instrument", bounded(event.dated_instrument, 64)},
                {"role", event.label == "basis-hedge" ? "hedge" : "dated"},
                {"accepted", event.accepted},
                {"state", bounded(event.order_state, 64)},
                {"side", bounded(event.direction, 32)},
                {"price_usd", bounded_number(event.price_usd)},
                {"amount_usd", bounded_number(event.amount_usd)},
                {"filled_amount_usd", bounded_number(event.filled_amount_usd)},
                {"purpose", bounded(event.purpose, 64)}};
            const auto line = outcome.dump();
            if (line.size() > 4096) {
                enabled_ = false;
                return;
            }
            stream_ << line << '\n';
            stream_.flush();
            if (!stream_) enabled_ = false;
        } catch (...) {
            enabled_ = false;
        }
    }

private:
    static std::string bounded(std::string_view value, std::size_t maximum) {
        return value.size() <= maximum ? std::string(value)
                                       : std::string(value.substr(0, maximum));
    }

    static double bounded_number(double value) noexcept {
        if (!std::isfinite(value)) return 0.0;
        constexpr double maximum = 1.0e18;
        if (value > maximum) return maximum;
        if (value < -maximum) return -maximum;
        return value;
    }

    std::ofstream stream_;
    std::string asset_;
    bool enabled_{false};
};


struct CommandLine {
    bool production = false;
    bool monitor = true;
    bool live = false;
    bool basis = false;
    bool full_layers = false;
    std::string asset = "BTC";
    std::string basis_data_path;
    unsigned run_seconds = 0;
    unsigned output_limit = 256;
    unsigned shutdown_grace_seconds = 5;
    double basis_min_fraction = 0.0005;
};

std::optional<unsigned> parse_unsigned(std::string_view value) {
    unsigned result = 0;
    const auto* first = value.data();
    const auto* last = first + value.size();
    const auto parsed = std::from_chars(first, last, result);
    if (parsed.ec != std::errc{} || parsed.ptr != last) return std::nullopt;
    return result;
}

std::optional<unsigned> parse_bounded_unsigned(std::string_view value, unsigned maximum) {
    const auto parsed = parse_unsigned(value);
    if (!parsed || *parsed > maximum) return std::nullopt;
    return parsed;
}

std::optional<double> parse_double(std::string_view value) {
    std::string copy(value);
    char* end = nullptr;
    const auto parsed = std::strtod(copy.c_str(), &end);
    if (end != copy.c_str() + copy.size() || !std::isfinite(parsed)) return std::nullopt;
    return parsed;
}

std::optional<std::string> normalize_asset(std::string_view value) {
    std::string normalized(value);
    for (char& character : normalized) {
        if (character >= 'a' && character <= 'z') {
            character = static_cast<char>(character - ('a' - 'A'));
        }
    }
    if (normalized != "BTC" && normalized != "ETH") return std::nullopt;
    return normalized;
}

std::optional<CommandLine> parse_arguments(int argc, char** argv) {
    CommandLine options;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument = argv[index];
        if (argument == "--production") {
            options.production = true;
        } else if (argument == "--live") {
            options.live = true;
            options.monitor = false;
        } else if (argument == "--full") {
            options.full_layers = true;
        } else if (argument == "--basis") {
            options.basis = true;
            options.live = true;
            options.monitor = false;
        } else if (argument == "--basis-min" && index + 1 < argc) {
            const auto minimum = parse_double(argv[++index]);
            if (!minimum || *minimum < 0.0) return std::nullopt;
            options.basis_min_fraction = *minimum;
        } else if (argument == "--basis-data" && index + 1 < argc) {
            const std::string_view path = argv[++index];
            if (path.empty()) return std::nullopt;
            options.basis_data_path = path;
        } else if (argument == "--monitor") {
            options.live = false;
            options.monitor = true;
        } else if (argument == "--run-seconds" && index + 1 < argc) {
            const auto seconds = parse_unsigned(argv[++index]);
            if (!seconds) return std::nullopt;
            options.run_seconds = *seconds;
        } else if (argument == "--output-limit" && index + 1 < argc) {
            const auto limit = parse_bounded_unsigned(argv[++index], kMaxOutputLimit);
            if (!limit) return std::nullopt;
            options.output_limit = *limit;
        } else if (argument == "--shutdown-grace" && index + 1 < argc) {
            const auto grace = parse_bounded_unsigned(argv[++index], kMaxShutdownGraceSeconds);
            if (!grace) return std::nullopt;
            options.shutdown_grace_seconds = *grace;
        } else if (argument == "--asset" && index + 1 < argc) {
            const auto asset = normalize_asset(argv[++index]);
            if (!asset) {
                std::cerr << "--asset must be BTC or ETH\n";
                return std::nullopt;
            }
            options.asset = *asset;
        } else if (argument == "--help") {
            std::cout << "Usage: deribit_engine_app [--production] [--monitor] "
                         "[--live] [--basis] [--basis-min N] [--basis-data PATH] "
                         "[--full] [--run-seconds N] [--asset BTC|ETH] "
                         "[--output-limit N] [--shutdown-grace N]\n";
            return std::nullopt;
        } else {
            return std::nullopt;
        }
    }
    return options;
}

std::string bounded_text(std::string_view value, std::size_t maximum = 96) {
    if (value.size() <= maximum) return std::string(value);
    return std::string(value.substr(0, maximum));
}

std::string event_line(const deribit::EngineEvent& event) {
    std::string line = "engine_event kind=" + std::to_string(static_cast<unsigned>(event.kind)) +
                       " state=" + event.state + " method=" + event.method +
                       " purpose=" + event.purpose + " accepted=" +
                       (event.accepted ? "true" : "false") + " bids=" +
                       std::to_string(event.bid_count) + " asks=" +
                       std::to_string(event.ask_count) + " queue_depth=" +
                       std::to_string(event.queue_depth);
    if (!event.empty_reason.empty()) line += " reason=" + event.empty_reason;
    if (event.exchange_code != 0) line += " exchange_code=" + std::to_string(event.exchange_code);
    return line;
}

}  // namespace

int main(int argc, char** argv) {
    const auto options = parse_arguments(argc, argv);
    if (!options) {
        if (argc > 1 && std::string_view(argv[1]) == "--help") return 0;
        for (int index = 1; index < argc; ++index) {
            if (std::string_view(argv[index]) == "--live") {
                std::cerr << "--live requires a positive --run-seconds\n";
                break;
            }
        }
        return 2;
    }
    if (options->basis && options->run_seconds == 0) {
        std::cerr << "--basis requires a positive --run-seconds\n";
        return 2;
    }
    if (options->basis && options->monitor) {
        std::cerr << "--basis is live-only\n";
        return 2;
    }
    if (options->basis && options->asset != "BTC") {
        std::cerr << "--basis requires --asset BTC\n";
        return 2;
    }

    if (options->live && options->run_seconds == 0) {
        std::cerr << "--live requires a positive --run-seconds\n";
        return 2;
    }
    const auto endpoint = options->production ? deribit::EndpointConfig::production()
                                              : deribit::EndpointConfig::testnet();
    deribit::EngineConfig config;
    config.basis_mode = options->basis;
    config.basis_min_fraction = options->basis_min_fraction;
    config.currency = options->asset;
    config.instrument = options->asset + "-PERPETUAL";
    config.quote_planner.minimum_order_usd = options->asset == "ETH" ? 1.0 : 10.0;
    config.monitor_mode = options->monitor;
    config.bollinger_enabled = options->live;
    config.credentials = deribit::Credentials::from_environment();

    BoundedOutput output(options->output_limit);
    BasisObservationSink basis_data(options->basis_data_path, options->asset);
    output.critical("startup mode=" + std::string(options->live ? "live" : "monitor") +
                    " endpoint=" + (options->production ? "production" : "testnet") +
                    " asset=" + options->asset + " instrument=" + config.instrument);
    config.event_callback = [&output, &basis_data](const deribit::EngineEvent& event) {
        basis_data.write(event);
        if (event.kind == deribit::EngineEventKind::TradingResponse) {
            std::string line = "ORDER " + std::string(event.accepted ? "ACCEPTED" : "REJECTED") +
                               " method=" + bounded_text(event.method) +
                               " side=" + bounded_text(event.direction) +
                               " id=" + bounded_text(event.order_id) +
                               " state=" + bounded_text(event.order_state);
            if (event.exchange_code != 0) {
                line += " exchange_code=" + std::to_string(event.exchange_code);
            }
            output.critical(std::move(line));
            return;
        }

        if (event.kind == deribit::EngineEventKind::Lifecycle) {
            output.critical("lifecycle state=" + event.state);
            return;
        }

        OutputClass category = OutputClass::Other;
        switch (event.kind) {
            case deribit::EngineEventKind::Synchronization:
                category = OutputClass::Synchronization;
                break;
            case deribit::EngineEventKind::QuotePlan:
                category = OutputClass::QuotePlan;
                break;
            case deribit::EngineEventKind::LimiterAdmission:
                category = OutputClass::LimiterAdmission;
                break;
            case deribit::EngineEventKind::OutboundRequest:
                category = OutputClass::OutboundRequest;
                break;
            default:
                break;
        }
        output.low(category, event_line(event));
    };
    if (options->live && !options->full_layers) {
        config.quote_planner.max_layers = 1;
        config.quote_planner.requested_layers = 1;
    }

    boost::asio::io_context io;
    auto transport = std::make_unique<deribit::WebSocketTransport>(io, endpoint);
    deribit::Engine engine(std::move(transport), std::move(config));
    boost::asio::steady_timer pump_timer(io);
    boost::asio::steady_timer duration_timer(io);
    boost::asio::steady_timer shutdown_timer(io);
    boost::asio::signal_set signals(io, SIGINT, SIGTERM);
    bool stopping = false;

    std::function<void(std::string_view)> stop_once;
    stop_once = [&](std::string_view reason) {
        if (stopping) return;
        stopping = true;
        output.critical("shutdown reason=" + std::string(reason));
        pump_timer.cancel();
        duration_timer.cancel();
        signals.cancel();
        engine.stop();
        if (options->shutdown_grace_seconds == 0) {
            io.stop();
            return;
        }
        shutdown_timer.expires_after(std::chrono::seconds(options->shutdown_grace_seconds));
        shutdown_timer.async_wait([&](const boost::system::error_code& error) {
            if (!error) io.stop();
        });
    };

    signals.async_wait([&](const boost::system::error_code& error, int) {
        if (!error) stop_once("signal");
    });
    engine.start();
    output.critical("readiness state=starting");

    std::function<void(const boost::system::error_code&)> pump;
    pump = [&](const boost::system::error_code& error) {
        if (error || stopping) return;
        engine.pump();
        pump_timer.expires_after(std::chrono::milliseconds(10));
        pump_timer.async_wait(pump);
    };
    pump_timer.expires_after(std::chrono::milliseconds(10));
    pump_timer.async_wait(pump);

    if (options->run_seconds > 0) {
        duration_timer.expires_after(std::chrono::seconds(options->run_seconds));
        duration_timer.async_wait([&](const boost::system::error_code& error) {
            if (!error) stop_once("timeout");
        });
    }

    // A zero monitor duration means run until SIGINT/SIGTERM. Live mode is
    // explicitly required to provide a positive duration above.
    io.run();
    stop_once("event_loop_exit");
    output.critical("cleanup complete");
    output.summary();
    return 0;
}
