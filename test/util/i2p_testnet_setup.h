#pragma once

#include "async_sleep.h"
#include "i2p.h"
#include "i2p_testnet.h"
#include "i2p_tracker_server.h"
#include "namespaces.h"
#include "ouiservice/i2p/session.h"
#include "test_dir.h"
#include "unwrap.h"
#include "util/async.h"
#include <boost/asio/ip/tcp.hpp>
#include <boost/test/unit_test.hpp>
#include <chrono>
#include <utility>

namespace ouinet {

// A private I2P network with a BEP3 tracker on it. The tracker uses router
// `TRACKER_ROUTER`, tests use the other routers for their nodes.
struct I2pTestnetSetup {
  static constexpr size_t TRACKER_ROUTER = 0;

  I2pTestnet testnet;
  I2pTrackerServer tracker;

  static I2pTestnetSetup start(const TestDir &root, Async yield) {
    using namespace std::chrono;

    auto start = steady_clock::now();

    auto testnet = unwrap(I2pTestnet::start(
        {i2pd_exe_path(), root.make_subdir("i2p-testnet").path()}, yield));

    // Creating I2P sessions fails until the routers have built some tunnels.
    for (int attempt = 0; attempt < 60; ++attempt) {
      auto tracker =
          I2pTrackerServer::start(testnet.sam_endpoint(TRACKER_ROUTER), yield);

      if (tracker) {
        BOOST_TEST_MESSAGE("I2P testnet with tracker started in "
                           << duration_cast<milliseconds>(steady_clock::now() -
                                                          start));
        return I2pTestnetSetup{std::move(testnet), std::move(*tracker)};
      }

      async_sleep(2s, yield);
    }

    BOOST_FAIL("Failed to start the I2P tracker on the testnet");
    std::unreachable();
  }

  asio::ip::tcp::endpoint sam_endpoint(size_t router) const {
    BOOST_REQUIRE_NE(router, TRACKER_ROUTER);
    return testnet.sam_endpoint(router);
  }

  // Creates an I2P session on the given router. Retries because session
  // creation fails while the router doesn't have enough tunnels yet.
  I2pSession create_session(size_t router, Async yield) const {
    using namespace std::chrono;

    for (int attempt = 0; attempt < 60; ++attempt) {
      if (auto session = I2pSession::create(sam_endpoint(router), yield))
        return std::move(*session);

      async_sleep(2s, yield);
    }

    BOOST_FAIL("Failed to create I2P session on router " << router);
    std::unreachable();
  }
};

} // namespace ouinet
