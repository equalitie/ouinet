#pragma once

#include "api.h"
#include "bittorrent/dht.h"
#include "util/trace.h"
#include <memory>

namespace ouisync {
class Session;
}

namespace ouinet::ouisync_service {

// BitTorrent DHT backed by the DHT of an Ouisync session.
//
// Ouisync runs its DHT on the same UDP socket as its QUIC listeners and
// announces the port of that socket. Peers found through this DHT can
// therefore be reached over `OuisyncSocket`s, which share that UDP socket.
//
// Normally created with `Ouisync::make_dht`.
class OUINET_OUISYNC_API OuisyncDht : public bittorrent::DhtBase {
public:
  // `sockets` must be `OuisyncSocket`-backed multiplexers opened on the same
  // session (see `Ouisync::network_sockets`); they are returned from
  // `sockets()`. Starts pinning the Ouisync DHT in the background (see
  // `all_ready()`).
  //
  // Holds only a weak reference to the session, so that stopping Ouisync is not
  // prevented by this DHT being alive. Once the session is gone, all operations
  // fail with `asio::error::not_connected`.
  OuisyncDht(Executor, std::weak_ptr<ouisync::Session>,
             std::vector<asio_utp::udp_multiplexer> sockets, Trace);

  ~OuisyncDht() override;

  // No-op: this DHT uses its own sockets (see `sockets()`). Returns the local
  // endpoint of the given socket.
  Promise<UdpEndpoint>::Future add_endpoint(asio_utp::udp_multiplexer) override;

  // TODO: Return our external endpoints as seen by other DHT nodes. Ouisync
  // doesn't expose them yet (`Session::get_external_addr_v*` uses STUN, not
  // the DHT).
  std::set<UdpEndpoint> wan_endpoints() const override { return {}; }

  // The sockets passed to the constructor.
  std::vector<asio_utp::udp_multiplexer> sockets() const override;

  // Ouisync announces the port of its QUIC listener socket.
  std::expected<std::set<UdpEndpoint>, sys::error_code>
  tracker_announce(bittorrent::NodeID infohash, Async) override;

  std::expected<std::set<UdpEndpoint>, sys::error_code>
  tracker_get_peers(bittorrent::NodeID infohash, Async) override;

  Executor get_executor() override;

  // True once the Ouisync DHT has been pinned (started). The sockets are
  // available from the start.
  bool all_ready() const override;

  // Same as `all_ready()`. Ouisync additionally waits for its DHT to bootstrap
  // at the start of every lookup.
  bool is_bootstrapped() const override;

  void wait_all_ready(Async) override;

  // Ouisync already filters out invalid ("martian") peers.
  bool is_peer_allowed(const UdpEndpoint &) const override { return true; }

private:
  struct State;
  std::shared_ptr<State> _state;
};

} // namespace ouinet::ouisync_service
