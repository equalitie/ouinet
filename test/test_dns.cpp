#define BOOST_TEST_MODULE ouinet_dns
#include <boost/test/unit_test.hpp>

#include "cxx/dns.h"
#include "task.h"
#include "util/async.h"
#include <boost/asio/spawn.hpp>
#include <chrono>

using namespace boost::asio;
using namespace boost::system;
using namespace ouinet;

BOOST_AUTO_TEST_CASE(valid_name) {
  io_context ctx;

  spawn(
      ctx,
      [](yield_context yield) {
        dns::Resolver resolver;

        auto expected = ip::address_v4({9, 9, 9, 9});
        auto actual = resolver.resolve("dns9.quad9.net", Async(yield));

        BOOST_REQUIRE(actual);
        BOOST_REQUIRE(std::find(actual->begin(), actual->end(), expected) !=
                      actual->end());
      },
      [](auto e) {
        if (e)
          std::rethrow_exception(e);
      });

  ctx.run();
}

BOOST_AUTO_TEST_CASE(invalid_name) {
  io_context ctx;

  spawn(
      ctx,
      [](yield_context yield) {
        dns::Resolver resolver;

        auto result = resolver.resolve("example.invalid", Async(yield));

        BOOST_REQUIRE(!result);
        BOOST_REQUIRE(result.error() == dns::Error::NotFound);
      },
      [](auto e) {
        if (e)
          std::rethrow_exception(e);
      });

  ctx.run();
}

BOOST_AUTO_TEST_CASE(cancellation_per_object) {
  io_context ctx;

  dns::Resolver resolver;

  spawn(
      ctx,
      [&](yield_context yield) {
        auto result = resolver.resolve("example.com", Async(yield));

        BOOST_REQUIRE(!result);
        BOOST_REQUIRE(result.error() == error::operation_aborted);
      },
      [](auto e) {
        if (e)
          std::rethrow_exception(e);
      });

  post(ctx, [&]() { resolver.close(); });

  ctx.run();
}

BOOST_AUTO_TEST_CASE(cancellation_per_operation) {
  io_context ctx;

  using Clock = std::chrono::steady_clock;

  Cancel cancel;
  bool cancelled = false;
  Clock::duration full_lookup;
  Clock::duration cancelled_lookup;

  spawn(
      ctx,
      [&](yield_context yield) {
        // Measure how long an uncancelled lookup takes, to check that the
        // cancelled one below is actually interrupted (`Async::Cancelled`
        // would be thrown after the lookup completes otherwise).
        {
          dns::Resolver resolver;
          auto start = Clock::now();
          auto result = resolver.resolve("example.com", Async(yield));
          full_lookup = Clock::now() - start;
          BOOST_REQUIRE(result);
        }

        dns::Resolver resolver;

        post(ctx, [&]() { cancel(); });

        auto start = Clock::now();
        try {
          std::ignore = resolver.resolve("example.org", Async(yield, cancel));
        } catch (const Async::Cancelled &) {
          cancelled = true;
        }
        cancelled_lookup = Clock::now() - start;
      },
      [](auto e) {
        if (e)
          std::rethrow_exception(e);
      });

  ctx.run();

  using std::chrono::duration_cast;
  using std::chrono::milliseconds;
  BOOST_TEST_MESSAGE("full lookup: "
                     << duration_cast<milliseconds>(full_lookup).count()
                     << "ms, cancelled lookup: "
                     << duration_cast<milliseconds>(cancelled_lookup).count()
                     << "ms");

  BOOST_REQUIRE(cancelled);
  BOOST_REQUIRE(cancelled_lookup < full_lookup / 2);
}
