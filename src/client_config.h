#pragma once

#include <set>
#include <sstream>
#include <vector>

#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/filesystem.hpp>

#include "api.h"
#include "bittorrent/bootstrap.h"
#include "cache_control.h"
#include "cache_type.h"
#include "constants.h"
#include "cxx/dns.h"
#include "endpoint.h"
#include "logger.h"
#include "namespaces.h"
#include "ouiservice/i2p/address.h"
#include "ouiservice/i2p/service.h"
#include "util.h"
#include "util/overloaded.h"
#include "util/sign.h"

namespace boost::program_options {
class variables_map;
class options_description;
} // namespace boost::program_options

namespace ouinet {

// TODO: move this to somewhere where both client and injector config has access
// to
#define _MAX_I2P_HOPS 8

// Announcements are processed one at a time in Android to avoid increasing
// battery usage
#ifdef __ANDROID__
const size_t default_max_simultaneous_announcements = 1;
#else
const size_t default_max_simultaneous_announcements = 16;
#endif

// Default priority for a metrics server when --metrics-server-priority is not
// used, or a particular server's slot in it is left as the default value. All
// servers sharing this priority land in a single tier, so leaving the option
// out entirely reproduces the flat, non-tiered fan-out behavior.
const int default_metrics_server_priority = 0;

struct MetricsServerConfig {
  util::Url url;
  std::optional<std::string> token;
  std::optional<asio::ssl::context> cacert;
  int priority = default_metrics_server_priority;
};

// Groups `servers` into tiers ordered by ascending priority (lowest value =
// highest priority = first). Servers keep their relative order within a tier.
OUINET_CLIENT_API
std::vector<std::vector<MetricsServerConfig *>>
group_servers_by_priority(std::vector<MetricsServerConfig> &servers);

struct MetricsConfig {
  bool enable_on_start = false;
  std::vector<MetricsServerConfig> servers;
  metrics::EncryptionKey encryption_key;
  uint64_t delete_after_seconds;

  static std::unique_ptr<MetricsConfig>
  parse(const boost::program_options::variables_map &);
};

struct OuisyncClientConfig {
  // Read token for the page index repository which contains directories one per
  // host name and inside them crawls of corresponding websites. If empty, using
  // ouisync as cache is disabled.
  std::string page_index_token;
  // Whether to use Ouisync as network transport layer.
  bool transport = false;
  // Endpoints to bind Ouisync networking to. Should typically contain one IPv4
  // and one IPv6 endpoint.
  std::vector<boost::asio::ip::udp::endpoint> udp_endpoints;
};

// ----

template <class... TypePairs> struct TypeValueMap {};

template <class K, class V, class... RestPairs>
struct TypeValueMap<std::pair<K, V>, RestPairs...>
    : public TypeValueMap<RestPairs...> {
  std::pair<K, V> value;

  template <class T> auto &get() {
    if constexpr (std::is_same_v<K, T>) {
      return value.second;
    } else {
      return TypeValueMap<RestPairs...>::template get<T>();
    }
  }

  template <class T> const auto &get() const {
    if constexpr (std::is_same_v<K, T>) {
      return value.second;
    } else {
      return TypeValueMap<RestPairs...>::template get<T>();
    }
  }
};

// ----

class OUINET_CLIENT_API ClientConfig {
  struct EnabledCaches {
    bool Bep5Http = false;
    bool Bep3HTTPOverI2P = false;
    bool Ouisync = false;

    bool get(CacheType) const;
    void set(CacheType, bool);
    bool is_any_cache_enabled() const;
    bool is_injecting_cache_enabled() const;
  };

  using InjectorEndpoints = TypeValueMap<
      std::pair<CacheType::Bep5Http, std::optional<Endpoint>>,
      // TODO: Also allow swarms
      std::pair<CacheType::Bep3HTTPOverI2P, std::optional<I2pAddress>>>;

public:
  ClientConfig() = default;

  // Throws on error
  ClientConfig(int argc, const char *argv[]);

  ClientConfig(ClientConfig &&) = default;
  ClientConfig &operator=(ClientConfig &&) = default;

  ClientConfig(const ClientConfig &) = delete;
  ClientConfig &operator=(const ClientConfig &) = delete;

  const fs::path &repo_root() const { return _repo_root; }

  template <class CacheType> const auto &injector_endpoint() const {
    return _injector_endpoints.get<CacheType>();
  }

  const std::string &tls_injector_cert_path() const {
    return _tls_injector_cert_path;
  }

  std::shared_ptr<asio::ssl::context> origin_ssl_ctx() const {
    return _origin_ssl_ctx;
  }
  // reload_origin_ssl_ctx expects new_ctx to already have data from
  // updated_filename. If _origin_ca_cert_store_path is a directory, all other
  // files there will be loaded by reload_origin_ssl_ctx.
  // This expectation is here because ca-updater already loads the newly
  // downloaded file to verify if the downloaded data actually loads.
  // Since it's already loaded, there's no need to waste it.
  void reload_origin_ssl_ctx(asio::ssl::context &&new_ctx,
                             std::string_view updated_filename, Async &yield);

  size_t i2p_hops_per_tunnel() const { return _i2p_hops_per_tunnel; }

  const boost::optional<I2pAddress> &i2p_bep3_tracker() const {
    return _i2p_bep3_tracker;
  }

  const std::string &tls_ca_cert_cn() const { return _tls_ca_cert_cn; }

  const asio::ip::tcp::endpoint &local_endpoint() const { return _local_ep; }

  std::optional<uint16_t> udp_mux_port() const { return _udp_mux_port; }

  uint32_t udp_mux_rx_limit() const {
    // Value in Kbps
    return _udp_mux_rx_limit;
  }

  uint32_t udp_mux_rx_limit_in_bytes() const {
    // The value is set in Kbps in the configuration but required in bytes
    // by `UdpMultiplexer::maintain_max_rate_bytes_per_sec`.
    return _udp_mux_rx_limit * 1000 / 8;
  }

  bool is_cache_enabled(CacheType type) const {
    return _enabled_caches.get(type);
  }
  void enable_cache(const CacheType type, const bool enable) {
    _enabled_caches.set(type, enable);
  }
  bool is_injecting_cache_enabled() const {
    return _enabled_caches.is_injecting_cache_enabled();
  }

  boost::posix_time::time_duration max_cached_age() const {
    return _max_cached_age;
  }

  size_t max_simultaneous_announcements() const {
    return _max_simultaneous_announcements;
  }

  bool do_cache_private() const { return _cache_private; }

  const fs::path &cache_static_path() const { return _cache_static_path; }

  const fs::path &cache_static_content_path() const {
    return _cache_static_content_path;
  }

  boost::optional<std::string> bep5_bridge_swarm_name() const;

  bool is_bridge_announcement_enabled() const {
    return !_disable_bridge_announcement;
  }

  bool is_upnp_enabled() const { return !_disable_upnp; }

  bool is_local_peer_discovery_enabled() const {
    return !_disable_local_peer_discovery;
  }

  boost::optional<std::string> injector_credentials() const {
    return _injector_credentials;
  }

  asio::ip::tcp::endpoint front_end_endpoint() const {
    return _front_end_endpoint;
  }

  asio::local::stream_protocol::endpoint
  front_end_unix_socket_endpoint() const {
    return _front_end_unix_socket_endpoint;
  }

  const boost::optional<std::string> &front_end_access_token() const {
    return _front_end_access_token;
  }

  const boost::optional<std::string> &proxy_access_token() const {
    return _proxy_access_token;
  }

  boost::optional<sign::PublicKey> cache_http_pub_key() const {
    return _cache_http_pubkey;
  }

  const std::string &client_credentials() const { return _client_credentials; }
  std::string_view frontend_credentials() const {
    return _frontend_credentials;
  }

  std::string local_domain() const { return _local_domain; }

  dns::Config dns_config() const { return _dns_config; }

  uint64_t max_request_body_size() const {
    // The value is set in KiB in the configuration
    // and used in bytes by boost::beast
    return _max_req_body_size * 1024;
  }

  bool is_help() const { return _is_help; }

  void describe(std::ostream &os);

  // Is `nullptr` if metrics is disabled
  const MetricsConfig *metrics() const { return _metrics.get(); }

  // Is `nullptr` if metrics is disabled
  MetricsConfig *metrics() { return _metrics.get(); }

  // Use when debugging to add HTTP header fields to every request
  const std::map<std::string, std::string> &add_request_fields() const {
    return _add_request_fields;
  }

  const OuisyncClientConfig &ouisync_config() const { return _ouisync; }

  const std::optional<I2pService::Config> &i2p_service_config() const {
    return _i2p_service_config;
  }

private:
  boost::program_options::options_description description_full();

  // A restricted version of the above, only accepting persistent configuration
  // options, with no defaults nor descriptions.
  boost::program_options::options_description description_saved();

  void save_persistent();

public:
  using ExtraBtBsServers = std::set<bittorrent::bootstrap::Address>;

#define CHANGE_AND_SAVE_OPS(_CMP, _SET)                                        \
  {                                                                            \
    bool changed = !(_CMP);                                                    \
    if (changed) {                                                             \
      _SET;                                                                    \
      save_persistent();                                                       \
    }                                                                          \
  }
#define CHANGE_AND_SAVE(_F, _V) CHANGE_AND_SAVE_OPS((_V) == _F, _F = (_V))

  log_level_t log_level() const { return get_logger().get_threshold(); }
  void log_level(log_level_t level) {
    CHANGE_AND_SAVE_OPS(level == get_logger().get_threshold(),
                        get_logger().set_threshold(level));
  }

  const ExtraBtBsServers &bt_bootstrap_extras() const {
    return _bt_bootstrap_extras;
  }
  void bt_bootstrap_extras(ExtraBtBsServers bts) {
    CHANGE_AND_SAVE_OPS(bts == _bt_bootstrap_extras,
                        _bt_bootstrap_extras = std::move(bts));
  }

  bool bt_bootstrap_no_default() const { return _bt_bootstrap_no_default; }

  void bt_bootstrap_no_default(bool value) {
    CHANGE_AND_SAVE_OPS(value == _bt_bootstrap_no_default,
                        _bt_bootstrap_no_default = value);
  }

  bool bt_allow_martians() const { return _bt_allow_martians; }

  void bt_allow_martians(bool value) { _bt_allow_martians = value; }

  bool is_log_file_enabled() const { return _is_log_file_enabled(); }
  void is_log_file_enabled(bool v) {
    CHANGE_AND_SAVE_OPS(v == _is_log_file_enabled(), _is_log_file_enabled(v));
  }

  bool is_origin_access_enabled() const { return !_disable_origin_access; }
  void is_origin_access_enabled(bool v) {
    CHANGE_AND_SAVE(_disable_origin_access, !v);
  }
  // Could be blocked due to missing certs
  bool is_origin_access_usable() const noexcept {
    return !_disable_origin_access &&
           !_block_origin_access_due_to_missing_certs;
  }

  bool is_proxy_access_enabled() const { return !_disable_proxy_access; }
  void is_proxy_access_enabled(bool v) {
    CHANGE_AND_SAVE(_disable_proxy_access, !v);
  }

  bool is_injector_access_enabled() const { return !_disable_injector_access; }
  void is_injector_access_enabled(bool v) {
    CHANGE_AND_SAVE(_disable_injector_access, !v);
  }

  bool is_private_target_allowed() const { return _allow_private_targets; }

  bool is_https_proxy_enabled() const { return _https_proxy; }
  void is_https_proxy_enabled(const bool v) { _https_proxy = v; }

  bool is_https_frontend_enabled() const { return _https_frontend; }
  void is_https_frontend_enabled(const bool v) { _https_frontend = v; }

  bool is_frontend_post_requirement_enabled() const { return _frontend_post; }
  void is_frontend_post_requirement_enabled(const bool v) {
    _frontend_post = v;
  }

  const Trace &trace_root() const { return _trace_root; }

  std::string_view origin_ca_cert_store_path() const {
    return _origin_ca_cert_store_path;
  }
  bool is_origin_ca_cert_store_auto_update_enabled() const {
    return _origin_ca_cert_store_auto_update;
  }

#undef CHANGE_AND_SAVE_OPS
#undef CHANGE_AND_SAVE

private:
  bool _is_log_file_enabled() const {
    return get_logger().get_log_file() != nullptr;
  }

  void _is_log_file_enabled(bool v);

private:
  bool _is_help = false;
  fs::path _repo_root;
  fs::path _ouinet_conf_file = "ouinet-client.conf";
  fs::path _ouinet_conf_save_file = "ouinet-client.saved.conf";
  asio::ip::tcp::endpoint _local_ep;
  bool _https_proxy = false;
  std::optional<uint16_t> _udp_mux_port;
  uint32_t _udp_mux_rx_limit = udp_mux_rx_limit_client;
  InjectorEndpoints _injector_endpoints;
  std::string _tls_injector_cert_path;

  std::string _origin_ca_cert_store_path;
  bool _origin_ca_cert_store_auto_update;
  std::shared_ptr<asio::ssl::context> _origin_ssl_ctx;
  std::string _tls_ca_cert_cn = "Your own local Ouinet client";

  ExtraBtBsServers _bt_bootstrap_extras;
  bool _bt_bootstrap_no_default = false;
  bool _bt_allow_martians = false;
  bool _disable_origin_access = false;
  bool _block_origin_access_due_to_missing_certs = false;
  bool _disable_proxy_access = false;
  bool _disable_injector_access = false;
  asio::ip::tcp::endpoint _front_end_endpoint;
  bool _https_frontend = false;
  bool _frontend_post = false;
  asio::local::stream_protocol::endpoint _front_end_unix_socket_endpoint;
  boost::optional<std::string> _front_end_access_token;
  boost::optional<std::string> _proxy_access_token;
  bool _disable_bridge_announcement = false;
  bool _disable_upnp = false;
  bool _disable_local_peer_discovery = false;
  EnabledCaches _enabled_caches;

  boost::posix_time::time_duration _max_cached_age = default_max_cached_age;
  size_t _max_simultaneous_announcements =
      default_max_simultaneous_announcements;
  uint64_t _max_req_body_size = 102400;
  bool _cache_private = false;

  std::string _client_credentials;
  std::string _injector_credentials;
  std::string _frontend_credentials;

  fs::path _cache_static_path;
  fs::path _cache_static_content_path;
  boost::optional<sign::PublicKey> _cache_http_pubkey;
  std::string _local_domain;
  bool _allow_private_targets = false;
  std::map<std::string, std::string> _add_request_fields;

  dns::Config _dns_config;

  std::unique_ptr<MetricsConfig> _metrics;

  size_t _i2p_hops_per_tunnel = 3;
  boost::optional<I2pAddress> _i2p_bep3_tracker;

  OuisyncClientConfig _ouisync;
  std::optional<I2pService::Config> _i2p_service_config;

  Trace _trace_root;
};

} // namespace ouinet
