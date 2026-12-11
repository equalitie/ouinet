#pragma once

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/test/unit_test.hpp>

#include <chrono>
#include <utility>
#include <variant>

#include "../test/util/test_dir.h"
#include "async_sleep.h"
#include "namespaces.h"
#include "ouiservice/i2p/sam.h"
#include "ouiservice/i2p/service.h"
#include "ouiservice/i2p/session.h"
#include "util/async.h"
#include "util/select.h"

namespace ouinet {

// Path to the `i2pd` executable built by this project.
inline fs::path i2pd_exe_path() {
#if defined(_WIN32) || defined(MINGW)
  const char *i2pd_exe = "i2pd.exe";
#else
  const char *i2pd_exe = "i2pd";
#endif
  // Tests are in the `test` subdirectory of the build directory. Canonical so
  // this also works when started as e.g. `./test_i2p_fetch`.
  auto test_path = fs::canonical(
      fs::path(boost::unit_test::framework::master_test_suite().argv[0]));
  return test_path.parent_path().parent_path() / i2pd_exe;
}

// True when connecting failed because our router can't find the remote
// destination, e.g. because it hasn't published its lease set yet.
inline bool is_cant_reach_peer(const I2pSession::Error::Connect &e) {
  auto stream = std::get_if<Sam::Error::Stream>(&e.value);
  if (!stream)
    return false;
  auto status = std::get_if<Sam::Error::StreamStatus>(&stream->value);
  return status && status->result == "CANT_REACH_PEER";
}

// Connecting to a session which was just created fails with CANT_REACH_PEER
// until our router finds its destination, so retry on that.
inline asio::ip::tcp::socket connect_with_retry(I2pSession &session,
                                                const I2pAddress &remote_addr,
                                                Async yield) {
  using namespace std::chrono_literals;

  for (int attempt = 0; attempt < 60; ++attempt) {
    auto socket = session.connect(remote_addr, yield);
    if (socket)
      return std::move(*socket);
    if (!is_cant_reach_peer(socket.error()))
      BOOST_FAIL("Failed to connect: " << socket.error());
    BOOST_TEST_MESSAGE("Can't reach the destination yet: " << socket.error());
    async_sleep(1s, yield);
  }
  BOOST_FAIL("Failed to reach " << remote_addr);
  std::unreachable();
}

I2pService create_i2p_service(Async yield) {
  // Use the same i2pd datadir for all tests in hopes it'll help with
  // "reseeding".
  auto i2pd_data_dir = TestDir(TestDir::tests_root() / "i2pd.test.data");

  BOOST_TEST_MESSAGE("The `i2pd` executable path is set to "
                     << i2pd_exe_path());
  BOOST_TEST_MESSAGE("The `i2pd` data directory is set to  "
                     << i2pd_data_dir.path());

  auto i2p_service_config =
      I2pService::Config{I2pService::ConfigExternal{Sam::default_endpoint()},
                         I2pService::ConfigI2pdExe{
                             i2pd_exe_path(),
                             i2pd_data_dir.path() // datadir
                         },
                         I2pService::ConfigI2pdLib{
                             i2pd_data_dir.path() // datadir
                         }};

  using namespace std::chrono;
  using namespace std::chrono_literals;

  auto start = steady_clock::now();

  auto i2p_service =
      I2pService::start(i2p_service_config, yield.get_executor(), {}, {});

  auto max_wait = 5min;
  BOOST_TEST_MESSAGE("Waiting up to " << max_wait
                                      << " for I2P service to start");

  auto r = timeout(
      max_wait,
      [&](Async yield) { return i2p_service.await_running_state(yield); },
      yield);

  if (!r) {
    BOOST_FAIL("I2P service did not start within " << max_wait);
  } else if (!*r) {
    BOOST_FAIL("I2P service failed to start");
  }

  BOOST_TEST_MESSAGE("I2P service started in " << duration_cast<milliseconds>(
                         steady_clock::now() - start));

  return i2p_service;
}

} // namespace ouinet
