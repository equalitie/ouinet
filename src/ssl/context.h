#pragma once

#include <boost/asio/ssl/context.hpp>
#include <variant>

namespace ouinet::ssl {

// asio::ssl::context holding class.
// Can either hold one of two variants:
// reference to a hardcoded certificate with long enough object lifetime.
// example: inj_ctx, server_ssl_ctx
// shared_ptr of context which has finite lifetime.
// example: updateable cacert.pem
class SslContextVariant {
public:
  explicit SslContextVariant(asio::ssl::context &ctx) : _storage(ctx) {}

  // consumes context to make this object the initial holder of shared_ptr
  explicit SslContextVariant(asio::ssl::context &&ctx)
      : _storage(std::make_shared<asio::ssl::context>(std::move(ctx))) {}

  explicit SslContextVariant(std::shared_ptr<asio::ssl::context> ctx)
      : _storage(std::move(ctx)) {}

  [[nodiscard]]
  asio::ssl::context &get_ssl_context_ref() const {
    if (const auto *wrapper = std::get_if<0>(&_storage)) {
      return wrapper->get();
    }
    const auto &ptr = std::get<1>(_storage);
    if (!ptr) {
      throw std::invalid_argument("SSLContextVariant contains null shared_ptr");
    }
    return *ptr;
  }

private:
  std::variant<std::reference_wrapper<asio::ssl::context>,
               std::shared_ptr<asio::ssl::context>>
      _storage;
};

} // namespace ouinet::ssl
