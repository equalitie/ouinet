#define BOOST_TEST_MODULE test_udp_multiplexer
#include "asio_utp.hpp"
#include "util/async.h"
#include <bittorrent/udp_multiplexer.h>
#include <boost/asio.hpp>
#include <boost/test/data/test_case.hpp>
#include <boost/test/unit_test.hpp>
#include <task.h>
#include <utility>

namespace data = boost::unit_test::data;
using namespace ouinet;
using namespace ouinet::bittorrent;
using namespace boost::asio::ip;
using namespace std::chrono;
using namespace std::chrono_literals;

static void check_exception(const std::exception_ptr &e) {
  try {
    if (e) {
      std::rethrow_exception(e);
    }
  } catch (const std::exception &exception) {
    BOOST_FAIL("Test failed with exception: " << exception.what());
  } catch (...) {
    BOOST_FAIL("Test failed with unknown exception");
  }
}

template <class F>
  requires std::invocable<F, Async>
static void run(asio::io_context &ctx, F &&async_test) {
  asio::spawn(
      ctx,
      [async_test =
           std::forward<F>(async_test)](asio::yield_context yield) mutable {
        async_test(Async(std::move(yield)));
      },
      check_exception);

  ctx.run();
}

BOOST_DATA_TEST_CASE(test_rate_limiter,
                     data::make({0u, 100u, 200u, 500u, 1000u}) ^
                         data::make({1000, 1000, 1000, 1000, 1000}) ^
                         data::make({5, 10000, 5000, 2000, 5}),
                     limit, current, expected_delay_ms) {
  asio::io_context ctx;
  run(ctx, [exec = ctx.get_executor(), limit, expected_delay_ms,
            current](const Async &yield) {
    RateCounter counter{};
    counter.update(current);
    auto limiter = RateLimiter{exec, counter, limit};

    auto start_time = steady_clock::now();
    BOOST_REQUIRE(limiter.maintain_max_rate_bytes_per_sec(yield));
    auto end_time = steady_clock::now();

    auto elapsed_ms =
        duration_cast<milliseconds>(end_time - start_time).count();
    BOOST_TEST_MESSAGE("Elapsed time: " << elapsed_ms << " ms");
    BOOST_REQUIRE_LT(elapsed_ms, expected_delay_ms);
  });
}

BOOST_DATA_TEST_CASE(test_rate_limiter_cancellation,
                     data::make({100u, 200u, 500u}), limit) {
  asio::io_context ctx;

  run(ctx, [exec = ctx.get_executor(), limit](const Async &yield) {
    constexpr float current = 2000;
    constexpr auto cancel_delay = 1000ms;
    constexpr auto expected_delay_ms = 1500;
    RateCounter counter{};
    counter.update(current);
    auto limiter = RateLimiter{exec, counter, limit};

    auto y = yield;

    task::spawn_detached(exec,
                         [&y, exec, cancel_delay](asio::yield_context yield) {
                           asio::steady_timer timer{exec};
                           timer.expires_after(cancel_delay);
                           timer.async_wait(yield);
                           y.cancel();
                         });

    const auto start_time = steady_clock::now();
    BOOST_REQUIRE_THROW(std::ignore =
                            limiter.maintain_max_rate_bytes_per_sec(y),
                        Async::Cancelled);
    const auto end_time = steady_clock::now();

    const auto elapsed_ms =
        duration_cast<milliseconds>(end_time - start_time).count();
    BOOST_REQUIRE_LT(elapsed_ms, expected_delay_ms);
  });
}

static std::unique_ptr<UdpMultiplexer>
make_multiplexer(const asio::any_io_executor &exec) {
  asio_utp::udp_multiplexer m(exec);
  sys::error_code ec;
  m.bind(udp::endpoint(address_v4::loopback(), 0), ec);
  BOOST_REQUIRE(!ec);
  return std::make_unique<UdpMultiplexer>(std::move(m));
}

BOOST_AUTO_TEST_CASE(test_send_receive, *boost::unit_test::timeout(10)) {
  asio::io_context ctx;

  run(ctx, [exec = ctx.get_executor()](const Async &yield) {
    auto a = make_multiplexer(exec);
    auto b = make_multiplexer(exec);

    for (int i = 0; i < 3; ++i) {
      std::string message = "hello " + std::to_string(i);

      bool received = false;

      auto y = yield;
      y.spawn([&](Async yield) {
        udp::endpoint from;
        auto packet = b->receive(from, yield);
        BOOST_REQUIRE(packet);
        BOOST_CHECK_EQUAL(*packet, message);
        BOOST_CHECK_EQUAL(from, a->local_endpoint());
        received = true;
      });

      BOOST_REQUIRE(a->send(std::string(message), b->local_endpoint(), yield));

      // Wait for the receiver.
      while (!received) {
        asio::steady_timer timer(exec);
        timer.expires_after(10ms);
        BOOST_REQUIRE(timer.async_wait(yield));
      }
    }
  });
}

// Destroying the multiplexer aborts the pending receives and stops its
// internal loops (otherwise `ctx.run()` wouldn't return).
BOOST_AUTO_TEST_CASE(test_destroy_while_receiving,
                     *boost::unit_test::timeout(10)) {
  asio::io_context ctx;

  bool aborted = false;

  run(ctx, [&, exec = ctx.get_executor()](const Async &yield) {
    auto m = make_multiplexer(exec);

    auto y = yield;
    y.spawn([&](Async yield) {
      udp::endpoint from;
      auto packet = m->receive(from, yield);
      BOOST_REQUIRE(!packet);
      BOOST_CHECK_EQUAL(packet.error(), asio::error::operation_aborted);
      aborted = true;
    });

    asio::steady_timer timer(exec);
    timer.expires_after(10ms);
    BOOST_REQUIRE(timer.async_wait(yield));

    m.reset();
  });

  BOOST_CHECK(aborted);
}
