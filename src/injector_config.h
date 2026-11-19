#pragma once

#include <algorithm>
#include <set>

#include "api.h"
#include "bittorrent/bootstrap.h"
#include "constants.h"
#include "ouiservice/i2p/destination_keypair.h"
#include "ouiservice/i2p/service.h"
#include "util/sign.h"
#include "util/str.h"
#include "util/trace.h"
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/address_v6.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/program_options.hpp>
#include <boost/regex.hpp>

#include "cxx/dns.h"

namespace ouinet {
// TODO: move this to somewhere where both client and injector config has access
// to
#define _MAX_I2P_HOPS 8

template <class... Args> inline std::runtime_error error(Args &&...args) {
  return std::runtime_error(util::str(std::forward<Args>(args)...));
}

#define _HTTP_LOG_FILE_NAME "access.log"
static const fs::path http_log_file_name{_HTTP_LOG_FILE_NAME};

struct OuisyncInjectorConfig {
  // Use Ouisync as network transport layer.
  bool transport = false;
  // Endpoints to bind Ouisync networking to.
  std::vector<asio::ip::udp::endpoint> udp_endpoints;
};

class OUINET_INJECTOR_API InjectorConfig {
public:
  using ExtraBtBsServers = std::set<bittorrent::bootstrap::Address>;

  InjectorConfig() = default;
  InjectorConfig(InjectorConfig &&) = default;
  InjectorConfig &operator=(InjectorConfig &&) = default;

  InjectorConfig(const InjectorConfig &) = delete;
  InjectorConfig &operator=(const InjectorConfig &) = delete;

  // May thow on error.
  InjectorConfig(int argc, const char **argv);

  boost::program_options::options_description options_description();

  bool is_help() const { return _is_help; }

  const ExtraBtBsServers &bt_bootstrap_extras() const {
    return _bt_bootstrap_extras;
  }

  bool bt_bootstrap_no_default() const { return _bt_bootstrap_no_default; }

  bool bt_allow_martians() const { return _bt_allow_martians; }

  uint32_t udp_mux_rx_limit_in_bytes() const {
    // The value is set in Kbps in the configuration but required in bytes
    // by `UdpMultiplexer::maintain_max_rate_bytes_per_sec`.
    return _udp_mux_rx_limit * 1000 / 8;
  }

  boost::optional<size_t> open_file_limit() const { return _open_file_limit; }

  boost::filesystem::path repo_root() const { return _repo_root; }

  bool listen_on_i2p() const { return _listen_on_i2p; }

  size_t i2p_hops_per_tunnel() const { return _i2p_hops_per_tunnel; }

  std::string bep5_injector_swarm_name() const {
    return _bep5_injector_swarm_name;
  }

  asio::ip::udp::endpoint bittorrent_endpoint() const {
    if (_utp_tls_endpoint)
      return *_utp_tls_endpoint;
    if (_utp_endpoint)
      return *_utp_endpoint;
    return asio::ip::udp::endpoint(asio::ip::address_v4::any(), 4567);
  }

  boost::optional<asio::ip::tcp::endpoint> tcp_endpoint() const {
    return _tcp_endpoint;
  }

  boost::optional<asio::ip::tcp::endpoint> tcp_tls_endpoint() const {
    return _tcp_tls_endpoint;
  }

  boost::optional<asio::ip::udp::endpoint> utp_endpoint() const {
    return _utp_endpoint;
  }

  boost::optional<asio::ip::udp::endpoint> utp_tls_endpoint() const {
    return _utp_tls_endpoint;
  }

  std::string credentials() const { return _credentials; }

  bool is_proxy_enabled() const { return !_disable_proxy; }

  boost::optional<boost::regex> target_rx() const { return _target_rx; }

  bool is_private_target_allowed() const { return _allow_private_targets; }

  dns::Config dns_config() const { return _dns_config; }

  sign::SecretKey cache_private_key() const { return _ed25519_private_key; }

  std::shared_ptr<asio::ssl::context> origin_ssl_ctx() const {
    return _origin_ssl_ctx;
  }
  std::string_view origin_ca_cert_store_path() const {
    return _origin_ca_cert_store_path;
  }
  bool is_origin_ca_cert_store_auto_update_enabled() const {
    return _origin_ca_cert_store_auto_update;
  }
  // reload_origin_ssl_ctx expects new_ctx to already have data from
  // updated_filename. If _origin_ca_cert_store_path is a directory, all other
  // files there will be loaded by reload_origin_ssl_ctx.
  // This expectation is here because ca-updater already loads the newly
  // downloaded file to verify if the downloaded data actually loads.
  // Since it's already loaded, there's no need to waste it.
  void reload_origin_ssl_ctx(asio::ssl::context &&new_ctx,
                             std::string_view updated_filename, Async &yield);

  const std::optional<I2pService::Config> &i2p_service_config() const {
    return _i2p_service_config;
  }

  void store_i2p_destination_keypair(const I2pDestinationKeypair &) const;
  std::optional<I2pDestinationKeypair> load_i2p_destination_keypair() const;

  const OuisyncInjectorConfig &ouisync_config() const { return _ouisync; }

  const Trace &trace_root() const { return _trace_root; }

private:
  void setup_ed25519_private_key(const std::string &hex);

  bool _is_http_log_file_enabled() const;

  void _is_http_log_file_enabled(bool v);

private:
  bool _is_help = false;
  boost::filesystem::path _repo_root;
  ExtraBtBsServers _bt_bootstrap_extras;
  bool _bt_bootstrap_no_default = false;
  bool _bt_allow_martians = false;
  uint32_t _udp_mux_rx_limit = udp_mux_rx_limit_injector;
  boost::optional<size_t> _open_file_limit;
  bool _listen_on_i2p = false;
  size_t _i2p_hops_per_tunnel = 3;

  std::string _origin_ca_cert_store_path;
  bool _origin_ca_cert_store_auto_update;
  std::shared_ptr<asio::ssl::context> _origin_ssl_ctx;

  boost::optional<asio::ip::tcp::endpoint> _tcp_endpoint;
  boost::optional<asio::ip::tcp::endpoint> _tcp_tls_endpoint;
  boost::optional<asio::ip::udp::endpoint> _utp_endpoint;
  boost::optional<asio::ip::udp::endpoint> _utp_tls_endpoint;
  std::string _bep5_injector_swarm_name;
  boost::filesystem::path OUINET_CONF_FILE = "ouinet-injector.conf";
  std::string _credentials;
  bool _disable_proxy = false;
  boost::optional<boost::regex> _target_rx;
  bool _allow_private_targets = false;
  sign::SecretKey _ed25519_private_key;

  dns::Config _dns_config;
  std::optional<I2pService::Config> _i2p_service_config;
  OuisyncInjectorConfig _ouisync;
  Trace _trace_root;
};

} // namespace ouinet
