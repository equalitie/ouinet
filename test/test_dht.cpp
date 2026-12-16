#define BOOST_TEST_MODULE test_dht

#include <asio_utp/udp_multiplexer.hpp>
#include <boost/asio.hpp>
#include <boost/test/unit_test.hpp>
#include <chrono>
#include <iomanip>

#ifdef WITH_OUISYNC
#include <ouisync.hpp>
#include <ouisync/service.hpp>
#endif

#define private public
#include "bittorrent/dht_node.h"
#undef private

#include "async_sleep.h"
#include "bittorrent/dht_storage.h"
#include "bittorrent/mainline_dht.h"
#include "bittorrent/node_id.h"
#include "bittorrent/udp_multiplexer.h"
#include "constants.h"
#include "defer.h"
#include "ouiservice/ouisync/socket.h"
#include "util/debug.h"
#include "util/hash.h"
#include "util/wait_condition.h"

#include "util/async_test.h"
#include "util/dht.h"
#include "util/test_dir.h"
#include "util/unwrap.h"

using namespace std;
using namespace chrono;
using namespace ouinet;
using namespace ouinet::bittorrent;

using Clock = chrono::steady_clock;

// This should be in line with `bootstrap::bootstraps`, defined in
// `src/bittorrent/dht.cpp:1711`
vector<bootstrap::Address> bootstraps{
    "dht.libtorrent.org:25401",
    "dht.transmissionbt.com:6881"
    // Alternative bootstrap servers from the Ouinet project.
    ,
    "router.bt.ouinet.work"
    // Part of previous name (in case of DNS failure).
    ,
    asio::ip::make_address("168.222.245.126"),
    "routerx.bt.ouinet.work:5060" // squat popular UDP high port (SIP)
};

void init_without_bootstrapping(asio::any_io_executor exec, DhtNode &dht_node) {
  task::spawn_detached(exec, [&](auto yield) {
    dht_node._tracker = make_unique<Tracker>(exec);
    dht_node._data_store = make_unique<DataStore>(exec);

    dht_node._node_id = NodeID::zero();
    dht_node._next_transaction_id = 1;
  });

  task::spawn_detached(
      exec, [&](auto yield) { dht_node.receive_loop(Async(yield)); });
}

void do_bootstrap(asio::any_io_executor exec, DhtNode &dht_node) {
  task::spawn_detached(exec, [&](auto yield) {
    size_t success{0};

    cout << "server\t"
         << "my_ep\t"
         << "node_ep\t"
         << "ec_value\t"
         << "ec_message\t"
         << "elapsed_seconds" << endl;

    for (const auto &bs : bootstraps) {
      sys::error_code ec;
      Clock::time_point start;
      Clock::time_point now;

      start = Clock::now();
      auto result =
          dht_node.bootstrap_single(bs, Async(yield, dht_node._cancel));
      ec = result ? sys::error_code() : result.error();
      auto r = std::move(result).value_or(decltype(result)::value_type{});
      now = Clock::now();
      auto elapsed = duration_cast<seconds>(now - start).count();

      cout << bs << "\t" << r.my_ep << "\t" << r.node_ep << "\t" << ec.value()
           << "\t" << ec.message() << "\t" << elapsed << endl;

      if (!ec)
        success++;
    }

    auto success_rate = static_cast<double>(success) /
                        static_cast<double>(bootstraps.size()) * 100.;
    cout << "Success rate: " << fixed << setprecision(0) << success_rate << "% "
         << "(" << success << " of " << bootstraps.size() << ")" << endl;
    dht_node.stop();

    BOOST_TEST_CHECK(success_rate >= 40);
  });
}

BOOST_AUTO_TEST_CASE(test_bootstrap) {
  asio::io_context ctx;
  auto exec = ctx.get_executor();

  auto metrics_client = metrics::Client();
  auto metrics_dht = metrics_client.mainline_dht();
  auto dns_resolver = std::make_shared<dns::Resolver>();
  uint32_t rx_limit = udp_mux_rx_limit_client;

  asio_utp::udp_multiplexer mux(exec);

  {
    sys::error_code ec;
    mux.bind({asio::ip::address_v4::any(), 0}, ec);
    BOOST_REQUIRE(!ec);
  }

  DhtNode dht_node(std::move(mux), metrics_dht.dht_node_ipv4(), dns_resolver,
                   rx_limit, {}, {}, {});

  init_without_bootstrapping(exec, dht_node);
  do_bootstrap(exec, dht_node);
  ctx.run();
}

BOOST_AUTO_TEST_CASE(test_local) {
  get_logger().set_threshold(DEBUG);

  async_test([](Async yield) {
    auto start = steady_clock::now();
    auto nodes = spawn_dht_nodes(8, yield);
    auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);

    cout << nodes.size() << " nodes bootstrapped in " << elapsed.count()
         << "ms." << endl;

    NodeID infohash = util::sha1_digest("hello world");

    {
      auto peers =
          unwrap(nodes[0]->tracker_announce(infohash, std::nullopt, yield));
      BOOST_REQUIRE(peers.empty());
    }

    {
      auto actual = unwrap(nodes[1]->tracker_get_peers(infohash, yield));
      auto expected = nodes[0]->local_endpoints();

      BOOST_REQUIRE_EQUAL_COLLECTIONS(actual.begin(), actual.end(),
                                      expected.begin(), expected.end());
    }
  });
}

// Cancel tracker operations at various points. They must throw
// `Async::Cancelled`, and must not return before the coroutines they spawn
// finish, because those reference their locals. (A violation of the latter
// rarely crashes, so this needs a build with `WITH_ASAN` to catch reliably.)
BOOST_AUTO_TEST_CASE(test_tracker_cancel) {
  async_test([](Async yield) {
    auto nodes = spawn_dht_nodes(8, yield);

    NodeID infohash = util::sha1_digest("hello cancel");

    auto announce = [&](size_t i, Async yield) {
      return nodes[i % nodes.size()]->tracker_announce(infohash, std::nullopt,
                                                       yield);
    };

    auto get_peers = [&](size_t i, Async yield) {
      return nodes[i % nodes.size()]->tracker_get_peers(infohash, yield);
    };

    // How long the uncancelled operations take.
    auto start = steady_clock::now();
    unwrap(announce(0, yield));
    unwrap(get_peers(1, yield));
    auto full = steady_clock::now() - start;

    const size_t steps = 40;
    size_t cancelled = 0;

    for (size_t i = 0; i < steps; ++i) {
      WaitCondition wc(yield.get_executor());
      auto y = yield;

      y.spawn([&, i, lock = wc.lock()](Async yield) {
        try {
          std::ignore = announce(i, yield);
          std::ignore = get_peers(i + 1, yield);
        } catch (const Async::Cancelled &) {
          ++cancelled;
        }
      });

      async_sleep(full * i / steps, yield);
      y.cancel();

      unwrap(wc.wait(yield.suppress_cancel()));
    }

    BOOST_TEST_MESSAGE("cancelled " << cancelled << " out of " << steps);
    BOOST_CHECK_GT(cancelled, 0);

    // Anything still running now would use freed memory.
    nodes.clear();
  });
}

#ifdef WITH_OUISYNC

// Run DHT using Ouisync as the network transport.
BOOST_AUTO_TEST_CASE(test_ouisync) {
  get_logger().set_threshold(DEBUG);
  ouisync_service::init_log();

  const int node_count = 2;

  struct OuisyncNode {
    TestDir dir;
    ouisync::Service service;
    ouisync::Session session;
  };

  async_test([](Async yield) {
    TestDir root;

    std::vector<OuisyncNode> ouisync_nodes;

    auto cleanup = defer([&] {
      for (auto &node : ouisync_nodes) {
        unwrap(node.service.stop(yield));
      }
    });

    for (int i = 0; i < node_count; ++i) {
      auto name = util::str("node-", i);
      auto dir = root.make_subdir(name);

      ouisync::Service service(yield.get_executor());
      unwrap(service.start(dir.path(), name.c_str(), yield));
      auto session = unwrap(ouisync::Session::connect(dir.path(), yield));
      unwrap(session.bind_network({"quic/127.0.0.1:0"}, yield));

      ouisync_nodes.emplace_back(std::move(dir), std::move(service),
                                 std::move(session));
    }

    std::vector<asio_utp::udp_multiplexer> sockets;
    sockets.reserve(ouisync_nodes.size());

    for (auto &node : ouisync_nodes) {
      auto ouisync_socket = unwrap(ouisync_service::OuisyncSocket::open(
          node.session, asio::ip::udp::v4(), yield));

      asio_utp::udp_multiplexer socket(yield.get_executor());
      socket.bind(std::make_unique<ouisync_service::OuisyncSocket>(
          std::move(ouisync_socket)));

      sockets.push_back(std::move(socket));
    }

    auto dht_nodes = spawn_dht_nodes(std::move(sockets), yield);

    NodeID infohash = util::sha1_digest("hello world");

    {
      auto peers =
          unwrap(dht_nodes[0]->tracker_announce(infohash, std::nullopt, yield));
      BOOST_REQUIRE(peers.empty());
    }

    {
      auto actual = unwrap(dht_nodes[1]->tracker_get_peers(infohash, yield));
      auto expected = dht_nodes[0]->local_endpoints();

      BOOST_REQUIRE_EQUAL_COLLECTIONS(actual.begin(), actual.end(),
                                      expected.begin(), expected.end());
    }
  });
}

#endif // ifdef WITH_OUISYNC
