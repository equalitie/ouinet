#pragma once

#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <stdexcept>

#include <boost/asio/ssl.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include "api.h"
#include "generic_stream.h"
#include "or_throw.h"
#include "ssl/context.h"
#include "util/async.h"
#include "util/ssl_stream.h"

namespace ouinet::ssl::util {

static const long ONE_HOUR = 60 * 60;
static const long ONE_YEAR = 60 * 60 * 24 * 365;

// Add extension using V3 code: we can set the config file as nullptr
// because we wont reference any other sections.
static inline void x509_add_ext(X509 *cert, int nid, const char *value) {
  X509_EXTENSION *ex;
  X509V3_CTX ctx;
  // This sets the 'context' of the extensions.
  // No configuration database
  X509V3_set_ctx_nodb(&ctx);
  // Issuer and subject certs: both the target since it is self signed,
  // no request and no CRL
  X509V3_set_ctx(&ctx, cert, cert, nullptr, nullptr, 0);
  ex = X509V3_EXT_conf_nid(nullptr, &ctx, nid, (char *)value);

  if (!ex)
    throw std::runtime_error("Failed to add X509 extension");

  X509_add_ext(cert, ex, -1);
  X509_EXTENSION_free(ex);
}

static inline std::string read_bio(BIO *bio) {
  char *data = nullptr;
  long length = BIO_get_mem_data(bio, &data);
  return std::string(data, length);
};

// Perform an SSL client handshake over the given stream `con`
// and return an SSL-tunneled stream using it as a lower layer.
//
// The verification is done for the given `host` name (if non-empty),
// using SNI.  Verification against a valid CA is done in any case.
template <class Stream>
static inline std::expected<ouinet::GenericStream, sys::error_code>
client_handshake(Stream &&con, ouinet::ssl::SslContextVariant ssl_ctx,
                 const std::string &host, Async yield) {
  using namespace std;
  using namespace ouinet;
  namespace ssl = boost::asio::ssl;

  boost::system::error_code ec;

  auto ssl_sock = SslStream<Stream>(std::move(con), std::move(ssl_ctx));
  bool check_host = host.length() > 0;

  if (check_host)
    ssl_sock->set_verify_callback(ssl::host_name_verification(host));

  // Set Server Name Indication (SNI).
  // As seen in ``http_client_async_ssl.cpp`` Boost Beast example.
  if (check_host &&
      !::SSL_set_tlsext_host_name(ssl_sock->native_handle(), host.c_str()))
    ec = {static_cast<int>(::ERR_get_error()),
          boost::asio::error::get_ssl_category()};

  if (ec)
    return std::unexpected(ec);

  auto slot = yield.cancel_slot([&] { ssl_sock->next_layer().close(); });
  auto r = ssl_sock->async_handshake(ssl::stream_base::client, yield);

  if (!r)
    return std::unexpected(r.error());

  return GenericStream(std::move(ssl_sock));
}

static inline boost::asio::ssl::context
get_server_context(const std::string &cert_chain,
                   const std::string &private_key, const std::string &dh) {
  namespace ssl = boost::asio::ssl;
  ssl::context ssl_context{ssl::context::tls_server};

  ssl_context.set_options(ssl::context::default_workarounds |
                          ssl::context::no_sslv2 | ssl::context::single_dh_use);

  ssl_context.use_certificate_chain(
      asio::buffer(cert_chain.data(), cert_chain.size()));

  ssl_context.use_private_key(
      asio::buffer(private_key.data(), private_key.size()),
      ssl::context::file_format::pem);

  ssl_context.use_tmp_dh(asio::buffer(dh.data(), dh.size()));

  ssl_context.set_password_callback(
      [](std::size_t, ssl::context_base::password_purpose) {
        assert(0 && "TODO: Not yet supported");
        return "";
      });

  return ssl_context;
}

OUINET_COMMON_API void load_tls_ca_certificates(asio::ssl::context &ctx);
OUINET_COMMON_API void load_system_tls_ca_certificates(asio::ssl::context &ctx,
                                                       sys::error_code &ec);
OUINET_COMMON_API void load_tls_ca_certificates(asio::ssl::context &ctx,
                                                const std::string &path_str);

} // namespace ouinet::ssl::util
