#pragma once

#include <boost/asio/experimental/channel.hpp>
#include <boost/asio/ssl.hpp>

#include "../ouiservice.h"
#include "../util/async.h"
#include "../util/cancel.h"
#include "api.h"
#include "ssl/context.h"

namespace ouinet {

namespace ouiservice {

// Wraps TLS over an existing service.
class OUINET_COMMON_API TlsOuiServiceServer
    : public OuiServiceImplementationServer {
public:
  using BaseServicePtr = std::unique_ptr<OuiServiceImplementationServer>;

  TlsOuiServiceServer(asio::any_io_executor ex, BaseServicePtr base,
                      asio::ssl::context &_server_ssl_ctx)
      : _ex(std::move(ex)), _base(std::move(base)),
        _server_ssl_ctx(_server_ssl_ctx), _accept_queue(_ex, 256) {};

  [[nodiscard]]
  sys::error_code start_listen(Async) override;
  void stop_listen() override;

  [[nodiscard]]
  std::expected<GenericStream, sys::error_code> accept(Async) override;

  ~TlsOuiServiceServer() override;

private:
  AsioExecutor _ex;
  BaseServicePtr _base;
  asio::ssl::context &_server_ssl_ctx;
  Cancel _cancel;
  asio::experimental::channel<void(sys::error_code, GenericStream)>
      _accept_queue;
};

class OUINET_COMMON_API TlsOuiServiceClient : public OuiServiceClient {
public:
  using BaseServicePtr = std::unique_ptr<OuiServiceClient>;

  TlsOuiServiceClient(BaseServicePtr base_,
                      ssl::SslContextVariant client_ssl_context)
      : _base(std::move(base_)),
        _client_ssl_context(std::move(client_ssl_context)) {}

  sys::error_code start(Async yield) override { return _base->start(yield); }

  [[nodiscard]]
  std::expected<GenericStream, sys::error_code> connect(Async) override;

private:
  BaseServicePtr _base;
  ssl::SslContextVariant _client_ssl_context;
};

} // namespace ouiservice
} // namespace ouinet
