#pragma once

#include "api.h"
#include "bittorrent/bootstrap.h"
#include "request.h"
#include "session.h"
#include "util/condition_variable.h"
#include "util/executor.h"
#include <asio_utp/udp_multiplexer.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <expected>
#include <string>
#include <vector>

namespace ouinet {
class Async;
namespace bittorrent {
class DhtBase;
}
} // namespace ouinet
namespace ouisync {
class FileStream;
}

namespace ouinet::ouisync_service {

class OUINET_OUISYNC_API Ouisync {
public:
  Ouisync(const util::AsioExecutor &exec, boost::filesystem::path,
          std::string page_index_token,
          std::vector<boost::asio::ip::udp::endpoint> bind);
  Ouisync(const Ouisync &) = delete;
  Ouisync(Ouisync &&) = default;
  Ouisync operator=(const Ouisync &) = delete;

  [[nodiscard]]
  sys::error_code start(Async);
  void stop();

  bool is_running() const;

  [[nodiscard]]
  std::expected<Session, sys::error_code>
  load(const CacheOuisyncRetrieveRequest &, Async);

  // Returns UDP sockets sharing the UDP socket of Ouisync's QUIC listeners
  // (one for each bound IP version). They are opened on the first call and
  // the same ones are returned on every subsequent call, so that everything
  // using them (uTP, DHT) shares a single uTP context per UDP port. This is
  // needed because Ouisync delivers every incoming datagram to all of its
  // side channel sockets, and a uTP context resets connections it doesn't
  // know about.
  [[nodiscard]]
  std::expected<std::vector<asio_utp::udp_multiplexer>, sys::error_code>
      network_sockets(Async);

  // Creates a BitTorrent DHT backed by this Ouisync instance's DHT. Waits
  // until Ouisync has been started. The DHT uses the sockets returned from
  // `network_sockets`.
  //
  // Configures Ouisync's DHT (for the whole session) to bootstrap from the
  // servers in `bootstrap` and, if `allow_local` is true, to accept peers on
  // the local network or localhost (`--bt-allow-martians`).
  [[nodiscard]]
  std::expected<std::shared_ptr<bittorrent::DhtBase>, sys::error_code>
  make_dht(const bittorrent::bootstrap::Config &bootstrap, bool allow_local,
           Async);

private:
  // Waits until `_impl` has been set by `start`.
  sys::error_code wait_for_impl(Async);

  boost::filesystem::path _service_dir;
  boost::filesystem::path _store_dir;
  boost::filesystem::path _mount_dir;
  std::vector<boost::asio::ip::udp::endpoint> _bind;
  std::string _page_index_token;

  struct Impl;
  std::shared_ptr<Impl> _impl;
  ConditionVariable _impl_cv; // notified when `_impl` has been set.
  // Notified when `network_sockets` finishes opening the sockets.
  ConditionVariable _sockets_cv;
};

OUINET_OUISYNC_API void init_log();
OUINET_OUISYNC_API bool is_implemented();

} // namespace ouinet::ouisync_service

namespace ouinet {

namespace util::file_io {
[[nodiscard]] std::expected<size_t, sys::error_code>
file_size(ouisync::FileStream &file);
[[nodiscard]] std::expected<void, sys::error_code>
fseek(ouisync::FileStream &file, size_t pos);
} // namespace util::file_io

} // namespace ouinet
