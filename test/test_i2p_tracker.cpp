#define BOOST_TEST_MODULE i2p_tracker
#include <boost/test/unit_test.hpp>

#include <boost/asio/read.hpp>
#include <boost/asio/spawn.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast.hpp>
#include <boost/filesystem.hpp>

#include "bittorrent/node_id.h"
#include "logger.h"
#include "namespaces.h"
#include "ouiservice/i2p/session.h"
#include "ouiservice/i2p/tracker.h"
#include "util/async.h"
#include "util/i2p_testnet_setup.h"
#include "util/test_dir.h"
#include "util/trace.h"
#include "util/unwrap.h"
#include "util/wait_condition.h"

using namespace ouinet;
using namespace bittorrent;
using namespace std::string_literals;
namespace test = boost::unit_test;

void handle_exception(std::exception_ptr ep) {
  try {
    if (ep)
      std::rethrow_exception(ep);
  } catch (std::exception const &e) {
    BOOST_ERROR("Exception: " << e.what());
  } catch (...) {
    BOOST_ERROR("Unknown exception");
  }
}

void spawn(auto &ctx, auto work) {
  asio::spawn(
      ctx,
      [work = std::move(work)](asio::yield_context yield) mutable {
        // Wrap `asio::yield_context` in `Async` and pass `Trace`
        // to it for convenient logging.
        work(Async(
            yield,
            Trace(boost::unit_test::framework::current_test_case().p_name)));
      },
      [](std::exception_ptr ep) {
        // We don't expect exceptions, results from async actions using
        // `Async` are all of type `std::expected` and we explicitly check
        // their `.has_value()`.
        try {
          if (ep)
            std::rethrow_exception(ep);
        } catch (std::exception const &e) {
          BOOST_ERROR("Exception: " << e.what());
        } catch (...) {
          BOOST_ERROR("Unknown exception");
        }
      });
}

BOOST_AUTO_TEST_CASE(tracker_status) {
  get_logger().set_threshold(DEBUG);

  asio::io_context ctx;

  TestDir root;

  spawn(ctx, [&](Async yield) mutable {
    auto i2p = I2pTestnetSetup::start(root, yield);

    auto session = i2p.create_session(1, yield);

    auto socket = connect_with_retry(session, i2p.tracker.address(), yield);

    BOOST_TEST_MESSAGE("Sending HTTP GET");

    http::request<http::empty_body> request{http::verb::get, "/", 11};
    request.set(http::field::host, "example.i2p");
    request.set(http::field::user_agent, "Ouinet/1.0");

    unwrap(http::async_write(socket, request, yield));

    beast::flat_buffer buffer;
    http::response<http::string_body> response;
    unwrap(http::async_read(socket, buffer, response, yield));

    BOOST_TEST_MESSAGE("Tracker response:\n" << response);
    BOOST_REQUIRE_EQUAL(response.result(), http::status::ok);
  });

  ctx.run();
}

BOOST_AUTO_TEST_CASE(code) {
  auto b64 = "Qo~SVEYJFh5FohxpiIo8KGnj~OWPcbm1ETN-0U5hdhZCj9JURgkWHkWiHGmIijwoa"
             "eP85Y9xubURM37RTmF2FkKP0lRGCRYeRaIcaYiKPChp4~zlj3G5tREzftFOYXYWQo"
             "~SVEYJFh5FohxpiIo8KGnj~OWPcbm1ETN-0U5hdhZCj9JURgkWHkWiHGmIijwoaeP"
             "85Y9xubURM37RTmF2FkKP0lRGCRYeRaIcaYiKPChp4~zlj3G5tREzftFOYXYWQo~S"
             "VEYJFh5FohxpiIo8KGnj~OWPcbm1ETN-0U5hdhZCj9JURgkWHkWiHGmIijwoaeP85"
             "Y9xubURM37RTmF2FkKP0lRGCRYeRaIcaYiKPChp4~zlj3G5tREzftFOYXYWQo~SVE"
             "YJFh5FohxpiIo8KGnj~OWPcbm1ETN-0U5hdhZCj9JURgkWHkWiHGmIijwoaeP85Y9"
             "xubURM37RTmF2FnwQ-JVjbg9XyJpj4p9ELXcZIvqhD-Lw7o7DdtocrNQ9BQAEAAcA"
             "AA==";

  auto expected_b32 = "up476ksq55ggimakh45q2pjfaz4n5ptsjmxpsxcrebnhk72lgmrq"s +=
      I2pAddress::B32::SUFFIX;

  auto calculated_b32 = unwrap(I2pAddress::B64::parse(b64)).to_b32();

  BOOST_REQUIRE_EQUAL(calculated_b32.as_str(), expected_b32);
}

BOOST_AUTO_TEST_CASE(announce_and_get_peers) {
  get_logger().set_threshold(DEBUG);

  asio::io_context ctx;

  TestDir root;

  auto create_tracker = [](const I2pTestnetSetup &i2p, size_t router,
                           Async yield) -> I2pTrackerClient {
    auto session = i2p.create_session(router, yield);
    return I2pTrackerClient(std::make_shared<I2pSession>(std::move(session)),
                            i2p.tracker.address());
  };

  spawn(ctx, [&](Async yield) mutable {
    auto i2p = I2pTestnetSetup::start(root, yield);

    // Each client uses its own router
    auto tracker_a = create_tracker(i2p, 1, yield);
    auto tracker_b = create_tracker(i2p, 2, yield);

    auto infohash = NodeID::random();

    auto a_b32_addr = tracker_a.get_session()->local_addr().to_b32();

    BOOST_TEST_MESSAGE("Announcing infohash " << infohash);

    // Retries until the tracker is reachable from both clients' routers
    tracker_a.handshake(yield);
    tracker_b.handshake(yield);

    unwrap(tracker_a.announce(infohash, yield));

    BOOST_TEST_MESSAGE("Retrieving peers");
    auto peers = unwrap(tracker_b.get_peers(infohash, yield));

    // We're announcing to a random infohash, so apart from us no one
    // should have announced to it. And the tracker won't send us our own
    // address.
    BOOST_REQUIRE_EQUAL(peers.size(), 1);

    auto peer = *peers.begin();
    BOOST_REQUIRE_EQUAL(peer, a_b32_addr);

    std::string message_tx = "hello world";

    WaitCondition wc(yield.get_executor());

    yield.spawn([&, lock = wc.lock()](auto yield) {
      BOOST_TEST_MESSAGE("Server accepting");
      auto socket = unwrap(tracker_a.get_session()->accept(yield));
      std::string message_rx(message_tx.size(), '\0');
      BOOST_TEST_MESSAGE("Server reading message");
      unwrap(asio::async_read(socket, asio::buffer(message_rx), yield));
      BOOST_REQUIRE_EQUAL(message_tx, message_rx);
      BOOST_TEST_MESSAGE("Server done");
    });

    yield.spawn([&, s = tracker_b.get_session(), lock = wc.lock()](auto yield) {
      BOOST_TEST_MESSAGE("Client connecting");
      auto socket = connect_with_retry(*s, peer, yield);
      BOOST_TEST_MESSAGE("Client sending message");
      unwrap(asio::async_write(socket, asio::buffer(message_tx), yield));
      BOOST_TEST_MESSAGE("Client done");
    });

    wc.wait(yield);
  });

  ctx.run();
}
