#pragma once

#include "namespaces.h"
#include "ouiservice/i2p/i2pd.h"
#include <boost/asio/ip/tcp.hpp>
#include <boost/filesystem/path.hpp>
#include <expected>
#include <vector>

namespace ouinet {

class Async;

// A private I2P network made of `i2pd` processes listening on 127.0.0.1.
//
// The routers use their own NetID so they never talk to the main I2P network,
// and they bootstrap from a local reseed file containing each other's router
// infos instead of from the public reseed servers.
//
// Requires ouinet to be built with `WITH_I2PD_EXE`.
class I2pTestnet {
public:
  struct Config {
    fs::path i2pd_exe_path;
    // Router data (keys, netDb, ...) is stored in subdirectories of this
    // directory and reused if it already exists.
    fs::path root_dir;
    size_t router_count = 10;
    // i2pd tries to reseed when it knows fewer than 5 floodfills.
    size_t floodfill_count = 5;
    // Must not be 2, that's the main I2P network.
    int net_id = 77;
  };

  // Returns once every router has its SAM bridge listening. It takes some
  // more time (around half a minute) before the routers have built enough
  // tunnels for SAM sessions to be created.
  [[nodiscard]]
  static std::expected<I2pTestnet, sys::error_code> start(Config, Async);

  size_t router_count() const { return _routers.size(); }

  // Endpoint of the SAM bridge of the `router`-th router.
  asio::ip::tcp::endpoint sam_endpoint(size_t router) const;

private:
  I2pTestnet(std::vector<I2pd> routers) : _routers(std::move(routers)) {}

  std::vector<I2pd> _routers;
};

} // namespace ouinet
