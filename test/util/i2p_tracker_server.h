#pragma once

#include "namespaces.h"
#include "ouiservice/i2p/address.h"
#include "ouiservice/i2p/session.h"
#include <boost/asio/ip/tcp.hpp>
#include <expected>
#include <memory>

namespace ouinet {

class Async;

// A BitTorrent tracker reachable over I2P, for tests which can't use a
// tracker on the main I2P network (e.g. tests using `I2pTestnet`).
//
// It implements just the subset of the zzzot/opentracker HTTP API which
// `I2pTrackerClient` uses: announces to "/a" with the announcing peer's
// destination in the `ip` parameter, `event=stopped` and compact responses.
// It also serves a plain text status page on "/". Peers never expire.
class I2pTrackerServer {
public:
  // Creates an I2P session through the SAM bridge at `sam_endpoint` and starts
  // serving requests on it.
  [[nodiscard]]
  static std::expected<I2pTrackerServer, I2pSession::Error::Create>
  start(asio::ip::tcp::endpoint sam_endpoint, Async);

  // Pass this to `I2pTrackerClient` or ouinet's `--i2p-bep3-tracker`.
  I2pAddress::B32 address() const;

  I2pTrackerServer(I2pTrackerServer &&) = default;
  I2pTrackerServer &operator=(I2pTrackerServer &&) = default;

  ~I2pTrackerServer();

private:
  struct Impl;

  I2pTrackerServer(std::shared_ptr<Impl> impl) : _impl(std::move(impl)) {}

  // Shared with the coroutines serving requests.
  std::shared_ptr<Impl> _impl;
};

} // namespace ouinet
