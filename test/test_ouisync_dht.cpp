#define BOOST_TEST_MODULE test_ouisync_dht

#include <array>
#include <asio_utp/socket.hpp>
#include <asio_utp/udp_multiplexer.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <boost/test/unit_test.hpp>
#include <chrono>
#include <fstream>
#include <ouisync.hpp>
#include <ouisync/service.hpp>

#include "async_sleep.h"
#include "defer.h"
#include "logger.h"
#include "ouiservice/ouisync/dht.h"
#include "ouiservice/ouisync/ouisync.h"
#include "ouiservice/ouisync/socket.h"
#include "util/debug.h"
#include "util/hash.h"
#include "util/str.h"
#include "util/wait_condition.h"

#include "util/async_test.h"
#include "util/test_dir.h"
#include "util/unwrap.h"

using namespace ouinet;
using namespace std::chrono_literals;
using boost::asio::ip::udp;
using ouinet::bittorrent::NodeID;
using ouinet::ouisync_service::OuisyncDht;
using ouinet::ouisync_service::OuisyncSocket;

namespace {

// Name of the file in the Ouisync config dir where the IPv4 DHT contacts are
// stored. Ouisync bootstraps its DHT from them on startup.
const char *dht_contacts_file_v4 = "dht_contacts_v4.txt";

struct Node {
  TestDir dir;
  ouisync::Service service;
  std::shared_ptr<ouisync::Session> session;
};

// Starts an Ouisync node with its DHT restricted to localhost. If
// `bootstrap` is given, the node's DHT bootstraps from it.
Node start_node(const TestDir &root, const std::string &name,
                std::optional<udp::endpoint> bootstrap, Async yield) {
  auto dir = root.make_subdir(name);

  if (bootstrap) {
    std::ofstream(dir.path() / dht_contacts_file_v4)
        << util::str(*bootstrap) << "\n";
  }

  ouisync::Service service(yield.get_executor());
  unwrap(service.start(dir.path(), name.c_str(), yield));

  auto session = unwrap(ouisync::Session::connect(dir.path(), yield));
  // Don't use the default (mainline) routers.
  unwrap(session.set_dht_routers({}, yield));
  unwrap(session.set_local_dht_enabled(true, yield));
  unwrap(session.bind_network({"quic/127.0.0.1:0"}, yield));

  return Node{std::move(dir), std::move(service),
              std::make_shared<ouisync::Session>(std::move(session))};
}

udp::endpoint listener_endpoint(ouisync::Session &session, Async yield) {
  for (auto &s : unwrap(session.get_local_listener_addrs(yield))) {
    if (auto ep = ouisync_service::parse_quic_endpoint(s)) {
      return *ep;
    }
  }
  BOOST_FAIL("No QUIC listener");
  return {};
}

std::shared_ptr<OuisyncDht> make_dht(Node &node, Async yield) {
  std::vector<asio_utp::udp_multiplexer> sockets;

  for (auto &ouisync_socket :
       unwrap(OuisyncSocket::open_all(*node.session, yield))) {
    asio_utp::udp_multiplexer socket(yield.get_executor());
    socket.bind(std::make_unique<OuisyncSocket>(std::move(ouisync_socket)));
    sockets.push_back(std::move(socket));
  }

  return std::make_shared<OuisyncDht>(yield.get_executor(), node.session,
                                      std::move(sockets),
                                      yield.trace().tag("dht"));
}

// A bootstrap node plus two peer nodes with a DHT each.
struct Swarm {
  TestDir root;
  std::vector<Node> nodes; // [0] is the bootstrap node
  std::vector<std::shared_ptr<OuisyncDht>> dhts;

  explicit Swarm(Async yield) {
    nodes.reserve(3);

    nodes.push_back(start_node(root, "bootstrap", std::nullopt, yield));
    // Make sure the bootstrap node's DHT is running.
    unwrap(nodes[0].session->pin_dht(yield));
    auto bootstrap_ep = listener_endpoint(*nodes[0].session, yield);

    for (auto name : {"a", "b"}) {
      nodes.push_back(start_node(root, name, bootstrap_ep, yield));
      dhts.push_back(make_dht(nodes.back(), yield));
    }

    for (auto &dht : dhts) {
      dht->wait_all_ready(yield);
    }
  }

  void stop(Async yield) {
    dhts.clear();

    for (auto &node : nodes) {
      node.session.reset();
      unwrap(node.service.stop(yield));
    }
  }
};

// Runs `tracker_get_peers` in a separate coroutine and cancels it once it's
// (likely) in progress. Returns whether the lookup ended with
// `Async::Cancelled`, and checks it ended promptly.
bool cancelled_lookup(OuisyncDht &dht, Async yield) {
  Cancel cancel;
  bool cancelled = false;
  WaitCondition wc(yield.get_executor());

  yield.spawn(cancel, [&, lock = wc.lock()](Async y) {
    try {
      std::ignore =
          dht.tracker_get_peers(util::sha1_digest("nobody has this"), y);
    } catch (const Async::Cancelled &) {
      cancelled = true;
    }
  });

  // Give the lookup time to start.
  async_sleep(100ms, yield);

  auto start = std::chrono::steady_clock::now();
  cancel();
  unwrap(wc.wait(yield));
  auto elapsed = std::chrono::steady_clock::now() - start;

  BOOST_CHECK_LT(elapsed, 1s);

  return cancelled;
}

} // namespace

BOOST_AUTO_TEST_CASE(test_announce_and_get_peers) {
  get_logger().set_threshold(DEBUG);
  ouisync_service::init_log();

  async_test([](Async yield) {
    Swarm swarm(yield);
    auto cleanup = defer([&] { swarm.stop(yield); });

    auto &dht_a = *swarm.dhts[0];
    auto &dht_b = *swarm.dhts[1];

    BOOST_REQUIRE(dht_a.all_ready());
    BOOST_REQUIRE(dht_a.is_bootstrapped());

    // The sockets share the UDP socket with the QUIC listener (and the DHT).
    auto endpoint_a = listener_endpoint(*swarm.nodes[1].session, yield);
    auto local_eps = dht_a.local_endpoints();
    BOOST_REQUIRE_EQUAL(local_eps.size(), 1);
    BOOST_REQUIRE_EQUAL(*local_eps.begin(), endpoint_a);

    NodeID infohash = util::sha1_digest("hello world");

    std::ignore = unwrap(dht_a.tracker_announce(infohash, yield));

    auto peers = unwrap(dht_b.tracker_get_peers(infohash, yield));
    BOOST_CHECK_MESSAGE(peers.count(endpoint_a), "peers " << debug(peers)
                                                          << " don't contain "
                                                          << endpoint_a);
  });
}

BOOST_AUTO_TEST_CASE(test_cancel_lookup) {
  ouisync_service::init_log();

  async_test([](Async yield) {
    Swarm swarm(yield);
    auto cleanup = defer([&] { swarm.stop(yield); });

    BOOST_CHECK(cancelled_lookup(*swarm.dhts[0], yield));

    // The DHT is still usable after a cancelled lookup.
    NodeID infohash = util::sha1_digest("after cancel");
    std::ignore = unwrap(swarm.dhts[0]->tracker_announce(infohash, yield));
    auto peers = unwrap(swarm.dhts[1]->tracker_get_peers(infohash, yield));
    BOOST_CHECK(peers.count(listener_endpoint(*swarm.nodes[1].session, yield)));
  });
}

// The DHT may get destroyed while a lookup is in progress, for example when
// it's owned by the object whose coroutine is doing the lookup.
BOOST_AUTO_TEST_CASE(test_destroy_during_lookup) {
  ouisync_service::init_log();

  async_test([](Async yield) {
    Swarm swarm(yield);
    auto cleanup = defer([&] { swarm.stop(yield); });

    auto dht = std::move(swarm.dhts[0]);

    bool cancelled = false;
    WaitCondition wc(yield.get_executor());

    yield.spawn([&, &dht_ref = *dht, lock = wc.lock()](Async y) {
      try {
        std::ignore =
            dht_ref.tracker_get_peers(util::sha1_digest("nobody has this"), y);
      } catch (const Async::Cancelled &) {
        cancelled = true;
      }
    });

    // Give the lookup time to start.
    async_sleep(100ms, yield);

    auto start = std::chrono::steady_clock::now();
    dht.reset();
    unwrap(wc.wait(yield));
    auto elapsed = std::chrono::steady_clock::now() - start;

    BOOST_CHECK(cancelled);
    BOOST_CHECK_LT(elapsed, 1s);
  });
}

BOOST_AUTO_TEST_CASE(test_session_gone) {
  ouisync_service::init_log();

  async_test([](Async yield) {
    Swarm swarm(yield);
    auto cleanup = defer([&] { swarm.stop(yield); });

    swarm.nodes[1].session.reset();

    auto r = swarm.dhts[0]->tracker_get_peers(util::sha1_digest("x"), yield);
    BOOST_REQUIRE(!r);
    BOOST_CHECK_EQUAL(r.error(), asio::error::not_connected);
  });
}

// `Ouisync::network_sockets` returns the same sockets on every call and the
// DHT from `Ouisync::make_dht` uses them too, so there is a single uTP context
// per UDP port. Ouisync delivers every incoming datagram to all of its side
// channel sockets, so if the DHT had sockets of its own, the uTP context of the
// other sockets (here the listening one) would reset connections made over the
// DHT's sockets, because it doesn't know them.
BOOST_AUTO_TEST_CASE(test_utp_over_dht_sockets) {
  ouisync_service::init_log();

  async_test([](Async yield) {
    TestDir root;

    ouisync_service::Ouisync ouisync(
        yield.get_executor(), root.path(), std::string(),
        {udp::endpoint(asio::ip::address_v4::loopback(), 0)});
    unwrap(ouisync.start(yield));
    auto cleanup = defer([&] { ouisync.stop(); });

    auto sockets = unwrap(ouisync.network_sockets(yield));
    auto dht = unwrap(ouisync.make_dht(
        bittorrent::bootstrap::Config().with_default(false), true, yield));
    auto dht_sockets = dht->sockets();

    BOOST_REQUIRE_EQUAL(sockets.size(), 1);
    BOOST_REQUIRE_EQUAL(dht_sockets.size(), 1);
    BOOST_REQUIRE_EQUAL(sockets[0].local_endpoint(),
                        dht_sockets[0].local_endpoint());

    // Listen on the sockets from `network_sockets` (as the client's uTP
    // server does).
    asio_utp::socket listener(yield.get_executor());
    {
      sys::error_code ec;
      listener.bind(sockets[0], ec);
      BOOST_REQUIRE(!ec);
    }

    WaitCondition done(yield.get_executor());

    yield.spawn([&, lock = done.lock()](Async yield) {
      // Ends with an error once the listener is closed below.
      std::ignore = listener.async_accept(yield);
    });

    // Peer on a regular UDP socket.
    asio_utp::socket peer(yield.get_executor());
    {
      sys::error_code ec;
      peer.bind({asio::ip::address_v4::loopback(), 0}, ec);
      BOOST_REQUIRE(!ec);
    }

    const std::string request(64 * 1024, 'q');
    const std::string response(64 * 1024, 'r');

    yield.spawn([&, lock = done.lock()](Async yield) {
      unwrap(peer.async_accept(yield));

      std::string buffer;
      unwrap(asio::async_read(
          peer, asio::dynamic_buffer(buffer, request.size()), yield));
      BOOST_REQUIRE(buffer == request);

      unwrap(asio::async_write(peer, asio::buffer(response), yield));

      // Wait for the other side to close the connection. asio_utp only drives
      // the socket (sending the rest of the data, processing ACKs) while some
      // operation on it is pending, so without this the tail of the response
      // would never be delivered. See also `test_ouisync_socket/test_utp`.
      std::array<char, 1> tail;
      auto r = peer.async_read_some(asio::buffer(tail), yield);
      BOOST_REQUIRE(!r);
      BOOST_REQUIRE_EQUAL(r.error(), asio::error::connection_reset);
    });

    // Connect to the peer over the DHT's socket (as the Bep5 client does).
    {
      asio_utp::socket client(yield.get_executor());
      sys::error_code ec;
      client.bind(dht_sockets[0], ec);
      BOOST_REQUIRE(!ec);

      unwrap(client.async_connect(peer.local_endpoint(), yield));
      unwrap(asio::async_write(client, asio::buffer(request), yield));

      std::string buffer;
      unwrap(asio::async_read(
          client, asio::dynamic_buffer(buffer, response.size()), yield));
      BOOST_REQUIRE(buffer == response);
    }

    // `client` is closed at the end of the scope above, which ends the read in
    // the peer coroutine.
    listener.close();
    unwrap(done.wait(yield));
  });
}
