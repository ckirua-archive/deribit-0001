#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/system/error_code.hpp>

#include "deribit/json_rpc.hpp"

namespace deribit {

struct EndpointConfig {
    std::string scheme = "wss";
    std::string host = "test.deribit.com";
    std::string service = "443";
    std::string target = "/ws/api/v2";
    bool verify_peer = true;

    [[nodiscard]] static EndpointConfig testnet();
    [[nodiscard]] static EndpointConfig production();
    [[nodiscard]] static std::expected<EndpointConfig, std::string>
    from_url(std::string_view url);
};

struct TransportHandlers {
    std::function<void(std::string)> on_text;
    std::function<void(boost::system::error_code)> on_error;
    std::function<void()> on_connected;
    std::function<void()> on_closed;
};

class ITransport {
public:
    virtual ~ITransport() = default;

    virtual void set_handlers(TransportHandlers handlers) = 0;

    void send(const JsonRpcRequest& request) { send_text(serialize(request)); }
    virtual void connect() = 0;
    virtual void send_text(std::string frame) = 0;
    virtual void close() = 0;
    [[nodiscard]] virtual bool is_open() const noexcept = 0;
};

class WebSocketTransport final : public ITransport {
public:
    explicit WebSocketTransport(boost::asio::io_context& io,
                                EndpointConfig endpoint = EndpointConfig::testnet(),
                                TransportHandlers handlers = {});
    ~WebSocketTransport() override;

    WebSocketTransport(const WebSocketTransport&) = delete;
    WebSocketTransport& operator=(const WebSocketTransport&) = delete;

    void set_handlers(TransportHandlers handlers) override;
    void connect() override;
    void send_text(std::string frame) override;
    void close() override;
    [[nodiscard]] bool is_open() const noexcept override;

private:
    using Tcp = boost::asio::ip::tcp;
    using Stream = boost::beast::websocket::stream<
        boost::asio::ssl::stream<Tcp::socket>>;
    using Strand = boost::asio::strand<boost::asio::io_context::executor_type>;

    enum class State : std::uint8_t {
        idle,
        resolving,
        connecting,
        tls_handshake,
        websocket_handshake,
        open,
        closing,
        closed,
    };

    void begin_connect();
    void begin_tls(std::shared_ptr<Stream> stream);
    void begin_websocket_handshake(std::shared_ptr<Stream> stream);
    void begin_read(std::shared_ptr<Stream> stream);
    void begin_write();
    void begin_close();
    void fail(std::shared_ptr<Stream> stream, boost::system::error_code error);
    void finish_closed(std::shared_ptr<Stream> stream);
    void emit_error(boost::system::error_code error);

    boost::asio::io_context& io_;
    Strand strand_;
    Tcp::resolver resolver_;
    boost::asio::ssl::context tls_context_;
    EndpointConfig endpoint_;
    TransportHandlers handlers_;
    std::shared_ptr<Stream> stream_;
    boost::beast::flat_buffer read_buffer_;
    std::deque<std::string> pending_writes_;
    State state_ = State::idle;
    bool write_active_ = false;
    bool close_requested_ = false;
    bool close_notified_ = true;
    std::atomic_bool open_{false};
};

}  // namespace deribit
