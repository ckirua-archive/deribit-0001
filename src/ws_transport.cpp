#include "deribit/ws_transport.hpp"

#include <openssl/ssl.h>

#include <boost/asio/post.hpp>
#include <stdexcept>
#include <boost/system/errc.hpp>

#include <utility>

namespace deribit {
namespace {

boost::system::error_code invalid_endpoint_error() {
    return boost::system::errc::make_error_code(
        boost::system::errc::invalid_argument);
}

boost::system::error_code not_connected_error() {
    return boost::system::errc::make_error_code(
        boost::system::errc::not_connected);
}

}  // namespace

EndpointConfig EndpointConfig::testnet() {
    return EndpointConfig{};
}

EndpointConfig EndpointConfig::production() {
    EndpointConfig endpoint;
    endpoint.host = "www.deribit.com";
    return endpoint;
}

std::expected<EndpointConfig, std::string>
EndpointConfig::from_url(std::string_view url) {
    constexpr std::string_view prefix = "wss://";
    if (!url.starts_with(prefix)) {
        return std::unexpected("endpoint must use the wss scheme");
    }

    const auto authority_start = prefix.size();
    const auto path_start = url.find('/', authority_start);
    const auto authority = url.substr(
        authority_start,
        path_start == std::string_view::npos ? std::string_view::npos
                                             : path_start - authority_start);
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return std::unexpected("endpoint authority is invalid");
    }

    EndpointConfig endpoint;
    const auto path = path_start == std::string_view::npos
                          ? std::string_view{"/ws/api/v2"}
                          : url.substr(path_start);
    endpoint.target = std::string(path);
    if (endpoint.target.empty() || endpoint.target.front() != '/') {
        return std::unexpected("endpoint path is invalid");
    }

    if (authority.front() == '[') {
        const auto bracket = authority.find(']');
        if (bracket == std::string_view::npos || bracket == 1) {
            return std::unexpected("endpoint host is invalid");
        }
        endpoint.host = std::string(authority.substr(1, bracket - 1));
        if (bracket + 1 < authority.size()) {
            if (authority[bracket + 1] != ':') {
                return std::unexpected("endpoint port is invalid");
            }
            endpoint.service = std::string(authority.substr(bracket + 2));
        }
    } else {
        const auto colon = authority.rfind(':');
        if (colon != std::string_view::npos) {
            endpoint.host = std::string(authority.substr(0, colon));
            endpoint.service = std::string(authority.substr(colon + 1));
        } else {
            endpoint.host = std::string(authority);
        }
    }

    if (endpoint.host.empty() || endpoint.service.empty()) {
        return std::unexpected("endpoint host or port is empty");
    }
    return endpoint;
}

WebSocketTransport::WebSocketTransport(boost::asio::io_context& io,
                                       EndpointConfig endpoint,
                                       TransportHandlers handlers)
    : io_(io),
      strand_(boost::asio::make_strand(io)),
      resolver_(strand_),
      tls_context_(boost::asio::ssl::context::tls_client),
      endpoint_(std::move(endpoint)),
      handlers_(std::move(handlers)) {
    if (endpoint_.scheme != "wss" || endpoint_.host.empty() ||
        endpoint_.service.empty() || endpoint_.target.empty() ||
        endpoint_.target.front() != '/') {
        throw std::invalid_argument("invalid secure WebSocket endpoint");
    }
    if (endpoint_.verify_peer) {
        tls_context_.set_default_verify_paths();
        tls_context_.set_verify_mode(boost::asio::ssl::verify_peer);
    } else {
        tls_context_.set_verify_mode(boost::asio::ssl::verify_none);
    }
}

WebSocketTransport::~WebSocketTransport() {
    resolver_.cancel();
    if (stream_) {
        boost::system::error_code ignored;
        boost::beast::get_lowest_layer(*stream_).cancel(ignored);
        boost::beast::get_lowest_layer(*stream_).close(ignored);
    }
}

void WebSocketTransport::set_handlers(TransportHandlers handlers) {
    boost::asio::post(strand_, [this, handlers = std::move(handlers)]() mutable {
        handlers_ = std::move(handlers);
    });
}

void WebSocketTransport::connect() {
    boost::asio::post(strand_, [this] { begin_connect(); });
}

void WebSocketTransport::begin_connect() {
    if (state_ != State::idle && state_ != State::closed) {
        return;
    }

    state_ = State::resolving;
    close_requested_ = false;
    close_notified_ = false;
    open_.store(false, std::memory_order_release);
    read_buffer_.consume(read_buffer_.size());
    stream_ = std::make_shared<Stream>(strand_, tls_context_);
    auto stream = stream_;

    resolver_.async_resolve(
        endpoint_.host, endpoint_.service,
        [this, stream](boost::system::error_code error,
                       Tcp::resolver::results_type results) {
            if (stream != stream_ || state_ != State::resolving) {
                return;
            }
            if (error) {
                fail(stream, error);
                return;
            }
            state_ = State::connecting;
            boost::asio::async_connect(
                boost::beast::get_lowest_layer(*stream), results,
                [this, stream](boost::system::error_code connect_error,
                               const Tcp::endpoint&) {
                    if (stream != stream_ || state_ != State::connecting) {
                        return;
                    }
                    if (connect_error) {
                        fail(stream, connect_error);
                        return;
                    }
                    begin_tls(stream);
                });
        });
}

void WebSocketTransport::begin_tls(std::shared_ptr<Stream> stream) {
    state_ = State::tls_handshake;
    if (SSL_set_tlsext_host_name(stream->next_layer().native_handle(),
                                 endpoint_.host.c_str()) != 1) {
        fail(stream, invalid_endpoint_error());
        return;
    }

    stream->next_layer().async_handshake(
        boost::asio::ssl::stream_base::client,
        [this, stream](boost::system::error_code error) {
            if (stream != stream_ || state_ != State::tls_handshake) {
                return;
            }
            if (error) {
                fail(stream, error);
                return;
            }
            begin_websocket_handshake(stream);
        });
}

void WebSocketTransport::begin_websocket_handshake(
    std::shared_ptr<Stream> stream) {
    state_ = State::websocket_handshake;
    stream->set_option(boost::beast::websocket::stream_base::timeout::suggested(
        boost::beast::role_type::client));
    stream->async_handshake(
        endpoint_.host + ":" + endpoint_.service, endpoint_.target,
        [this, stream](boost::system::error_code error) {
            if (stream != stream_ || state_ != State::websocket_handshake) {
                return;
            }
            if (error) {
                fail(stream, error);
                return;
            }
            state_ = State::open;
            open_.store(true, std::memory_order_release);
            if (handlers_.on_connected) {
                handlers_.on_connected();
            }
            begin_read(stream);
            if (!pending_writes_.empty()) {
                begin_write();
            }
        });
}

void WebSocketTransport::send_text(std::string frame) {
    boost::asio::post(
        strand_, [this, frame = std::move(frame)]() mutable {
            if (state_ != State::open || !stream_) {
                emit_error(not_connected_error());
                return;
            }
            pending_writes_.push_back(std::move(frame));
            if (!write_active_) {
                begin_write();
            }
        });
}

void WebSocketTransport::begin_write() {
    if (write_active_ || pending_writes_.empty() || state_ != State::open ||
        !stream_) {
        return;
    }
    write_active_ = true;
    auto stream = stream_;
    stream->text(true);
    stream->async_write(
        boost::asio::buffer(pending_writes_.front()),
        [this, stream](boost::system::error_code error, std::size_t) {
            if (stream != stream_) {
                return;
            }
            write_active_ = false;
            if (error) {
                fail(stream, error);
                return;
            }
            pending_writes_.pop_front();
            if (close_requested_) {
                begin_close();
            } else {
                begin_write();
            }
        });
}

void WebSocketTransport::begin_read(std::shared_ptr<Stream> stream) {
    stream->async_read(
        read_buffer_, [this, stream](boost::system::error_code error,
                                     std::size_t) {
            if (stream != stream_) {
                return;
            }
            if (error) {
                if (error == boost::beast::websocket::error::closed) {
                    finish_closed(stream);
                } else if (error != boost::asio::error::operation_aborted) {
                    fail(stream, error);
                } else {
                    finish_closed(stream);
                }
                return;
            }

            auto frame = boost::beast::buffers_to_string(read_buffer_.data());
            read_buffer_.consume(read_buffer_.size());
            if (handlers_.on_text) {
                handlers_.on_text(std::move(frame));
            }
            if (stream == stream_ && state_ == State::open) {
                begin_read(stream);
            }
        });
}

void WebSocketTransport::close() {
    boost::asio::post(strand_, [this] {
        if (state_ == State::idle || state_ == State::closed) {
            if (state_ == State::idle) {
                state_ = State::closed;
                finish_closed(stream_);
            }
            return;
        }
        close_requested_ = true;
        if (!write_active_) {
            begin_close();
        }
    });
}

void WebSocketTransport::begin_close() {
    if (!stream_ || state_ == State::closed || state_ == State::closing) {
        return;
    }
    if (state_ != State::open) {
        resolver_.cancel();
        boost::system::error_code ignored;
        boost::beast::get_lowest_layer(*stream_).cancel(ignored);
        boost::beast::get_lowest_layer(*stream_).close(ignored);
        finish_closed(stream_);
        return;
    }

    state_ = State::closing;
    open_.store(false, std::memory_order_release);
    pending_writes_.clear();
    auto stream = stream_;
    stream->async_close(
        boost::beast::websocket::close_code::normal,
        [this, stream](boost::system::error_code) { finish_closed(stream); });
}

void WebSocketTransport::fail(std::shared_ptr<Stream> stream,
                              boost::system::error_code error) {
    if (stream != stream_ || state_ == State::closed) {
        return;
    }
    emit_error(error);
    boost::system::error_code ignored;
    boost::beast::get_lowest_layer(*stream).cancel(ignored);
    boost::beast::get_lowest_layer(*stream).close(ignored);
    finish_closed(stream);
}

void WebSocketTransport::finish_closed(std::shared_ptr<Stream> stream) {
    if (stream && stream != stream_) {
        return;
    }
    if (state_ == State::closed && close_notified_) {
        return;
    }
    state_ = State::closed;
    write_active_ = false;
    close_requested_ = false;
    pending_writes_.clear();
    open_.store(false, std::memory_order_release);
    if (!close_notified_) {
        close_notified_ = true;
        if (handlers_.on_closed) {
            handlers_.on_closed();
        }
    }
}

void WebSocketTransport::emit_error(boost::system::error_code error) {
    if (handlers_.on_error) {
        handlers_.on_error(error);
    }
}

bool WebSocketTransport::is_open() const noexcept {
    return open_.load(std::memory_order_acquire);
}

}  // namespace deribit
