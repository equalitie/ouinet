#define BOOST_TEST_MODULE test_i2p_fetch
#include <boost/test/unit_test.hpp>

#include "async_sleep.h"
#include "bittorrent/mock_dht.h"
#include "client.h"
#include "injector.h"
#include "ouiservice/i2p/session.h"
#include "ouiservice/i2p/tracker.h"
#include "route.h"
#include "ssl/util.h"
#include "util/http_client.h"
#include "util/http_server.h"
#include "util/i2p_testnet_setup.h"
#include "util/random.h"
#include "util/request_builder.h"
#include "util/test_dir.h"
#include "util/unwrap.h"
#include <boost/asio.hpp>
#include <boost/asio/spawn.hpp>
#include <boost/beast/core.hpp>
#include <chrono>
#include <namespaces.h>

using namespace std;
using namespace ouinet;
using namespace std::chrono_literals;
using namespace boost::asio::ip;
using bittorrent::MockDht;
using tcp = asio::ip::tcp;

template <class Config>
static Config make_config(const std::vector<std::string> &args) {
  static constexpr auto c_str = [](const std::string &str) {
    return str.c_str();
  };

  std::vector<const char *> argv;
  std::transform(args.begin(), args.end(), std::back_inserter(argv), c_str);
  return Config(argv.size(), argv.data());
}

using Request = http::request<http::string_body>;
using Response = http::response<http::string_body>;

Request build_cache_request(util::Url url, Route route,
                            std::string resource_group) {
  return CacheRequestBuilder(url)
      .set_resource_group(resource_group)
      .set_route(route)
      .build();
}

Response fetch_through_client(const Client &client, Request req, Async yield) {
  boost::beast::tcp_stream stream(client.get_executor());

  unwrap(stream.async_connect(client.get_proxy_endpoint(), yield));
  unwrap(http::async_write(stream, req, yield));

  beast::flat_buffer b;
  Response res;

  unwrap(http::async_read(stream, b, res, yield));

  return res;
}

void check_exception(std::exception_ptr e) {
  try {
    if (e) {
      std::rethrow_exception(e);
    }
  } catch (const std::exception &e) {
    BOOST_FAIL("Test failed with exception: " << e.what());
  }
}

template <class F> void run(asio::io_context &ctx, F &&async_test) {
  using namespace std::chrono;

  std::optional<steady_clock::time_point> spawn_end;

  asio::spawn(
      ctx,
      [&spawn_end,
       async_test = std::move(async_test)](asio::yield_context yield) {
        async_test(Async(yield));
        spawn_end = steady_clock::now();
      },
      check_exception);

  ctx.run();

  // Test that after the test ended, the `ctx.run()` function exited in a timely
  // manner. If `!spawn_end` then the test threw an exception which already
  // makes the test fail.
  if (spawn_end) {
    auto elapsed = steady_clock::now() - *spawn_end;
    // TODO: Keep reducing the allowed timeout
    BOOST_REQUIRE_LT(elapsed, 5s);
  }
}

void wait_for_peer_on_tracker(I2pAddress::B32 tracker_addr,
                              bittorrent::NodeID infohash,
                              I2pAddress::B32 peer_addr,
                              asio::ip::tcp::endpoint sam_ep, Async yield) {
  auto session =
      std::make_shared<I2pSession>(unwrap(I2pSession::create(sam_ep, yield)));
  auto tracker = I2pTrackerClient(session, tracker_addr);
  for (int i = 0; i < 120; ++i) {
    auto peers = unwrap(tracker.get_peers(infohash, yield));
    if (peers.contains(peer_addr)) {
      return;
    }
    async_sleep(1s, yield);
  }
  BOOST_FAIL("Failed to wait for peer appearing on the tracker");
}

using Urls = std::vector<util::Url>;

struct TestCase {
  std::optional<HttpServer> server;
  bool parallel = false;
  Urls urls;
};

std::vector<Response>
fetch_through_client_sequential(Client &client, const Urls &urls, Route route,
                                std::string resource_group, Async yield) {
  std::vector<Response> responses;

  for (size_t i = 0; i < urls.size(); ++i) {
    auto &url = urls[i];
    responses.push_back(fetch_through_client(
        client, build_cache_request(url, route, resource_group), yield));
  }

  return responses;
}

std::vector<Response>
fetch_through_client_parallel(Client &client, const Urls &urls, Route route,
                              std::string resource_group, Async yield) {
  std::vector<Response> responses;

  responses.resize(urls.size());

  WaitCondition wc(yield.get_executor());

  for (size_t i = 0; i < urls.size(); ++i) {
    yield.spawn([&, i, lock = wc.lock()](Async yield) {
      responses[i] = fetch_through_client(
          client, build_cache_request(urls[i], route, resource_group), yield);
    });
  }

  unwrap(wc.wait(yield));

  return responses;
}

std::vector<Response> fetch_through_client(bool parallel, Client &client,
                                           const Urls &urls, Route route,
                                           std::string resource_group,
                                           Async yield) {
  if (parallel) {
    return fetch_through_client_parallel(client, urls, route, resource_group,
                                         yield);
  } else {
    return fetch_through_client_sequential(client, urls, route, resource_group,
                                           yield);
  }
}

// An integration test with three identities: the 'injector', a 'seeder' client
// and a 'leecher' client.
//
// * The 'seeder' client fetches a resource through the injector and stores it
// locally.
// * The 'leecher' client then fetches the resource from the 'seeder'.
//
// The test is using `MockDht` because the `MainlineDht` wouldn't work locally.
void test_storing_into_and_fetching_from_the_cache_case(asio::io_context &ctx,
                                                        const TestDir &root,
                                                        TestCase test_case) {
  // Logging is normally first enabled in either the Client or the Injector, but
  // we want to see log lines even before that (mainly from the I2P code).
  get_logger().set_threshold(DEBUG);

  const std::string injector_credentials = "username:password";
  const std::string i2p_fast_tunnel_hop_count = "1";

  auto swarms = std::make_shared<MockDht::Swarms>();

  run(ctx, [&, test_case = std::move(test_case)](Async yield) {
    auto i2p = I2pTestnetSetup::start(root, yield);
    auto tracker_addr = i2p.tracker.address();

    // Each node uses its own router
    auto injector_sam_ep = i2p.sam_endpoint(1);
    auto seeder_sam_ep = i2p.sam_endpoint(2);
    auto leecher_sam_ep = i2p.sam_endpoint(3);
    auto observer_sam_ep = i2p.sam_endpoint(4);

    BOOST_TEST_MESSAGE("Setting up injector");

    auto injector_config = std::vector<std::string>{
        "./no_injector_exec"s,
        "--repo"s,
        root.make_subdir("injector").string(),
        "--credentials"s,
        injector_credentials,
        "--listen-on-i2p=true"s,
        "--enable-i2p-service-ext"s,
        util::str(injector_sam_ep),
        "--trace-root=injector",
    };

    if (test_case.server) {
      injector_config.push_back("--origin-ca-cert-store-path="s +
                                test_case.server->certificate_path().string());
      injector_config.push_back("--allow-private-targets");
    }

    Injector injector(
        make_config<InjectorConfig>(std::move(injector_config)), ctx,
        std::make_shared<MockDht>("injector", ctx.get_executor(), swarms));

    BOOST_TEST_MESSAGE("Setting up seeder");

    auto seeder_config = std::vector<std::string>{
        "./no_client_exec"s,
        "--log-level=DEBUG"s,
        "--repo"s,
        root.make_subdir("seeder").string(),
        "--injector-credentials"s,
        injector_credentials,
        "--cache-type=bep3-http-over-i2p"s,
        "--cache-http-public-key"s,
        injector.cache_http_public_key(),
        "--injector-ep=i2p:" +
            unwrap(injector.i2p_address(yield)).to_b32().as_str(),
        "--i2p-bep3-tracker"s,
        tracker_addr.as_str(),
        "--injector-tls-cert-file"s,
        injector.tls_cert_file().string(),
        "--disable-origin-access"s,
        "--disable-proxy-access"s,
        "--i2p-hops-per-tunnel"s,
        i2p_fast_tunnel_hop_count,
        "--enable-i2p-service-ext"s,
        util::str(seeder_sam_ep),
        // XXX Bind to random ports to avoid clashes
        "--listen-on-tcp=127.0.0.1:0"s,
        "--front-end-ep=127.0.0.1:0"s,
        "--trace-root=seeder",
    };

    if (test_case.server) {
      seeder_config.push_back("--allow-private-targets");
    }

    Client seeder(ctx, make_config<ClientConfig>(std::move(seeder_config)),
                  [&ctx, swarms]() {
                    auto dht = std::make_shared<MockDht>(
                        "seeder", ctx.get_executor(), swarms);
                    dht->can_not_see("injector");
                    return dht;
                  });

    BOOST_TEST_MESSAGE("Setting up leecher");

    auto leecher_config = std::vector<std::string>{
        "./no_client_exec"s,
        "--log-level=DEBUG"s,
        "--repo"s,
        root.make_subdir("leecher").string(),
        "--cache-type=bep3-http-over-i2p"s,
        "--i2p-bep3-tracker"s,
        tracker_addr.as_str(),
        "--enable-i2p-service-ext"s,
        util::str(leecher_sam_ep),
        "--cache-http-public-key"s,
        injector.cache_http_public_key(),
        "--injector-tls-cert-file"s,
        injector.tls_cert_file().string(),
        "--disable-origin-access"s,
        "--disable-proxy-access"s,
        // Bind to random ports to avoid clashes
        "--listen-on-tcp=127.0.0.1:0"s,
        "--front-end-ep=127.0.0.1:0"s,
        "--trace-root=leecher",
    };

    if (test_case.server) {
      leecher_config.push_back("--allow-private-targets");
    }

    Client leecher(ctx, make_config<ClientConfig>(std::move(leecher_config)),
                   [&ctx, swarms]() {
                     auto dht = std::make_shared<MockDht>(
                         "leecher", ctx.get_executor(), swarms);
                     dht->can_not_see("seeder");
                     dht->can_not_see("injector");
                     return dht;
                   });

    BOOST_TEST_MESSAGE("Starting clients");

    // Clients are started explicitly
    seeder.start();
    leecher.start();

    auto resource_group =
        util::random::from_set(20, "0123456789abcdefghijklmnoprstuvxyz");

    BOOST_TEST_MESSAGE("Requesting control bodys from origin");

    std::vector<std::string> control_body;

    for (auto &url : test_case.urls) {
      BOOST_TEST_MESSAGE("    " << url);

      if (test_case.server) {
        asio::ssl::context ssl_ctx = test_case.server->ssl_context_for_client();
        control_body.push_back(
            unwrap(fetch_from_origin(url, ssl_ctx, yield)).body());
      } else {
        control_body.push_back(unwrap(fetch_from_origin(url, yield)).body());
      }
    }

    BOOST_TEST_MESSAGE("Seeder fetching through injector");

    {
      auto route = Route::PublicInjector{CacheType::Bep3HTTPOverI2P{}};

      auto responses =
          fetch_through_client(test_case.parallel, seeder, test_case.urls,
                               route, resource_group, yield);

      BOOST_REQUIRE_EQUAL(responses.size(), control_body.size());

      for (size_t i = 0; i < responses.size(); ++i) {
        BOOST_REQUIRE_EQUAL(responses[i].result(), http::status::ok);
        BOOST_REQUIRE_EQUAL(responses[i][http_::response_source_hdr],
                            http_::response_source_hdr_injector);
        BOOST_REQUIRE_EQUAL(responses[i].body(), control_body[i]);
      }
    }

    BOOST_TEST_MESSAGE("Waiting for seeder to announce on BEP3/I2P tracker");

    wait_for_peer_on_tracker(
        tracker_addr,
        leecher.compute_infohash_for_resource_group(resource_group),
        unwrap(seeder.local_i2p_address(yield)).to_b32(), observer_sam_ep,
        yield);

    // The leecher can only use the tracker once its I2P session exists. Its
    // tracker client is created right after that.
    BOOST_TEST_MESSAGE("Waiting for leecher's I2P session");
    unwrap(leecher.local_i2p_address(yield));

    BOOST_TEST_MESSAGE("Leecher fetching from seeder");

    {
      auto route = Route::DCache{CacheType::Bep3HTTPOverI2P{}};

      auto responses =
          fetch_through_client(test_case.parallel, leecher, test_case.urls,
                               route, resource_group, yield);

      BOOST_REQUIRE_EQUAL(responses.size(), control_body.size());

      for (size_t i = 0; i < responses.size(); ++i) {
        BOOST_REQUIRE_EQUAL(responses[i].result(), http::status::ok);
        BOOST_REQUIRE_EQUAL(responses[i][http_::response_source_hdr],
                            http_::response_source_hdr_dist_cache);
        BOOST_REQUIRE_EQUAL(responses[i].body(), control_body[i]);
      }
    }

    BOOST_TEST_MESSAGE("Stopping nodes");
    injector.stop();
    seeder.stop();
    leecher.stop();
  });
}

BOOST_AUTO_TEST_CASE(test_storing_into_and_fetching_from_the_cache__gitlab) {
  asio::io_context ctx;

  TestDir root;

  const util::Url url = unwrap(util::Url::from(
      "https://gitlab.com/ceno-app/ceno-android/-/raw/develop/LICENSE"));

  test_storing_into_and_fetching_from_the_cache_case(
      ctx, root, TestCase{std::nullopt, false, {url}});
}

BOOST_AUTO_TEST_CASE(test_storing_into_and_fetching_from_the_cache__local) {
  asio::io_context ctx;

  TestDir root;

  HttpServer server(ctx.get_executor(), root.make_subdir("server").path());
  auto url = server.add_resource("/", util::random::printable_ascii(512));

  test_storing_into_and_fetching_from_the_cache_case(
      ctx, root, TestCase{std::move(server), false, {url}});
}

BOOST_AUTO_TEST_CASE(
    test_storing_into_and_fetching_from_the_cache__local_many_sequential) {
  asio::io_context ctx;

  TestDir root;

  HttpServer server(ctx.get_executor(), root.make_subdir("server").path());

  std::vector<util::Url> urls;

  const size_t M = 1024 * 1024;

  // Randomly selected
  std::vector<size_t> body_sizes{
      0,           1,           2,           4,
      8,           128,         511,         513,
      1000,        1,           2,           4,
      8,           128,         511,         513,
      6020,        1830,        7040,        250,
      1849,        9271,        12,          89,
      1020,        1030,        2040,        2050,
      1 * M - 128, 1 * M + 128, 1 * M + 500, 2 * M - 1024,
  };

  for (size_t i = 0; i < body_sizes.size(); ++i) {
    auto path = util::str("/r", i);
    urls.push_back(server.add_resource(
        path, util::random::printable_ascii(body_sizes[i])));
  }

  test_storing_into_and_fetching_from_the_cache_case(
      ctx, root, TestCase{std::move(server), false, std::move(urls)});
}

BOOST_AUTO_TEST_CASE(
    test_storing_into_and_fetching_from_the_cache__local_many_parallel) {
  asio::io_context ctx;

  TestDir root;

  HttpServer server(ctx.get_executor(), root.make_subdir("server").path());

  std::vector<util::Url> urls;

  for (size_t i = 0; i < 32; ++i) {
    auto path = util::str("/r", i);
    urls.push_back(
        server.add_resource(path, util::random::printable_ascii(512)));
  }

  test_storing_into_and_fetching_from_the_cache_case(
      ctx, root, TestCase{std::move(server), true, std::move(urls)});
}

BOOST_AUTO_TEST_CASE(test_fetching_private_route) {
  asio::io_context ctx;

  TestDir root;

  HttpServer server(ctx.get_executor(), root.make_subdir("server").path());

  std::vector<util::Url> urls;

  for (size_t i = 0; i < 32; ++i) {
    auto path = util::str("/r", i);
    urls.push_back(
        server.add_resource(path, util::random::printable_ascii(1024)));
  }

  auto swarms = std::make_shared<MockDht::Swarms>();

  run(ctx, [&, server = std::move(server)](Async yield) {
    auto i2p = I2pTestnetSetup::start(root, yield);
    auto tracker_addr = i2p.tracker.address();

    auto injector_sam_ep = i2p.sam_endpoint(1);
    auto client_sam_ep = i2p.sam_endpoint(2);

    const std::string injector_credentials = "username:password";

    Injector injector(
        make_config<InjectorConfig>({
            "./no_injector_exec"s,
            "--log-level=DEBUG",
            "--repo"s,
            root.make_subdir("injector").string(),
            "--credentials"s,
            injector_credentials,
            // Because we're fetching from the local server
            "--allow-private-targets",
            "--listen-on-i2p=true"s,
            "--enable-i2p-service-ext"s,
            util::str(injector_sam_ep),
            "--trace-root=injector",
        }),
        ctx, std::make_shared<MockDht>("injector", ctx.get_executor(), swarms));

    Client client(ctx,
                  make_config<ClientConfig>({
                      "./no_client_exec"s,
                      "--log-level=DEBUG"s,
                      "--repo"s,
                      root.make_subdir("client").string(),
                      "--injector-credentials"s,
                      injector_credentials,
                      "--i2p-bep3-tracker"s,
                      tracker_addr.as_str(),
                      "--cache-type=bep3-http-over-i2p"s,
                      "--cache-http-public-key"s,
                      injector.cache_http_public_key(),
                      "--injector-ep=i2p:" +
                          unwrap(injector.i2p_address(yield)).to_b32().as_str(),
                      "--injector-tls-cert-file"s,
                      injector.tls_cert_file().string(),
                      "--enable-i2p-service-ext"s,
                      util::str(client_sam_ep),
                      "--disable-origin-access"s,
                      // Bind to random ports to avoid clashes
                      "--listen-on-tcp=127.0.0.1:0"s,
                      "--front-end-ep=127.0.0.1:0"s,
                      "--origin-ca-cert-store-path="s +
                          server.certificate_path().string(),
                      "--allow-private-targets",
                      "--trace-root=client",
                  }),
                  [&ctx, swarms]() {
                    auto dht = std::make_shared<MockDht>(
                        "client", ctx.get_executor(), swarms);
                    dht->can_not_see("injector");
                    return dht;
                  });

    // Clients are started explicitly
    client.start();

    auto ssl_ctx = server.ssl_context_for_client();

    for (uint16_t i = 0; i < urls.size(); ++i) {
      auto control_body =
          unwrap(fetch_from_origin(urls[i], ssl_ctx, yield)).body();

      auto rq = build_private_request(urls[i], CacheType::Bep3HTTPOverI2P{});
      auto rs = fetch_through_client(client, rq, yield);

      BOOST_REQUIRE_EQUAL(rs.result(), http::status::ok);
      BOOST_REQUIRE_EQUAL(rs[http_::response_source_hdr],
                          http_::response_source_hdr_proxy);
      BOOST_REQUIRE_EQUAL(rs.body(), control_body);
    }

    injector.stop();
    client.stop();
  });
}
