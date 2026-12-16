#define BOOST_TEST_MODULE async_completion_token
#include <boost/test/unit_test.hpp>

#include "defer.h"
#include "namespaces.h"
#include "util/async.h"
#include "util/wait_condition.h"
#include <boost/asio/any_completion_handler.hpp>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/associated_cancellation_slot.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/spawn.hpp>
#include <boost/asio/steady_timer.hpp>

#include "util/async_test.h"
#include "util/unwrap.h"

using namespace ouinet;
using namespace std::chrono_literals;

// Define async action for testing basic functionality before testing with asio
// IO objects. The `Args` are arguments that would normally be passed to a
// completion handler, such as `void()`, `void(sys::error_code)`,
// `void(sys::error_code, size_t)`,...
template <asio::completion_token_for<void(sys::error_code)> Token,
          class... Args>
auto action(Token token, Args &&...args) {
  using ExecType = decltype(token.get_executor());

  return asio::async_initiate<Token, void(Args...)>(
      [... args = std::forward<Args>(args)](auto handler) mutable {
        static_assert(
            std::is_same_v<asio::associated_executor_t<decltype(handler)>,
                           ExecType>);

        // Get the executor before `handler` is moved into the lambda below
        // (the order of evaluation of function arguments is unspecified).
        auto exec = asio::get_associated_executor(handler);

        asio::post(exec, [handler = std::move(handler),
                          ... args = std::forward<Args>(args)]() mutable {
          handler(std::forward<Args>(args)...);
        });
      },
      token);
}

// Get the return type of calling the above `action` when invoked with given
// arguments.
template <typename... Ts>
using ActionResult = decltype(action(std::declval<Ts>()...));

// Check that the types T1 and T2 are the same. Note that we could have used
// `static_assert(std::is_same_v<T1, T2>)`, but that would only show whether
// the assertion passed or not. The error message when using `check_same` also
// shows the types that were passed to it.
template <typename T1, typename T2> class check_same;
template <typename T> class check_same<T, T> {};

struct NoCopy {
  NoCopy() = default;
  NoCopy(NoCopy &&) = default;
  NoCopy(NoCopy const &) = delete;
};

BOOST_AUTO_TEST_CASE(static_return_types) {
  // For comparison
  static_assert(
      asio::completion_token_for<asio::yield_context, void(sys::error_code)>);
  static_assert(
      asio::completion_token_for<asio::yield_context &, void(sys::error_code)>);
  static_assert(asio::completion_token_for<asio::yield_context &&,
                                           void(sys::error_code)>);

  static_assert(asio::completion_token_for<Async, void(sys::error_code)>);
  static_assert(asio::completion_token_for<Async &, void(sys::error_code)>);
  static_assert(asio::completion_token_for<Async &&, void(sys::error_code)>);

  // Static test expected return types from calling `action` with different
  // arguments
  check_same<ActionResult<Async>, void>();
  check_same<ActionResult<Async, sys::error_code>,
             std::expected<void, sys::error_code>>();
  check_same<ActionResult<Async, sys::error_code, int>,
             std::expected<int, sys::error_code>>();

  // Prevent warnings about test not running any checks
  BOOST_CHECK(true);
}

BOOST_AUTO_TEST_CASE(return_values) {
  async_test([](Async yield) { unwrap(action(yield, sys::error_code{})); });

  async_test([](Async yield) {
    auto r = unwrap(action(yield, sys::error_code{}, 1));
    BOOST_REQUIRE_EQUAL(r, 1);
  });

  async_test(
      [](Async yield) { unwrap(action(yield, sys::error_code{}, NoCopy())); });

  async_test([](Async yield) {
    auto exp_ec = asio::error::operation_aborted;
    std::expected<void, sys::error_code> ex = action(yield, exp_ec);
    BOOST_REQUIRE(!ex.has_value());
    BOOST_REQUIRE_MESSAGE(ex.error() == exp_ec, ex.error().message());
  });

  async_test([](Async yield) {
    auto exp_ec = asio::error::operation_aborted;
    std::expected<void, sys::error_code> ex = action(yield, exp_ec);
    BOOST_REQUIRE(!ex.has_value());
    BOOST_REQUIRE_MESSAGE(ex.error() == exp_ec, ex.error().message());
  });
}

BOOST_AUTO_TEST_CASE(asio_timer) {
  async_test([](Async yield) {
    asio::steady_timer timer(yield.get_executor());
    timer.expires_after(10ms);
    unwrap(timer.async_wait(yield));
  });
}

BOOST_AUTO_TEST_CASE(cancel_timer) {
  async_test([](Async yield) {
    auto exec = yield.get_executor();

    WaitCondition wc(exec);
    asio::steady_timer timer(exec);

    // Make a copy so that calling `cancel` won't cancel the main `yield`.
    auto y = yield;
    auto slot = y.cancel_slot([&] { timer.cancel(); });

    bool started_waiting = false;
    y.spawn([&, lock = wc.lock()](auto yield) {
      timer.expires_after(asio::steady_timer::duration::max());
      started_waiting = true;
      timer.async_wait(yield);
      BOOST_FAIL("Unreachable");
    });

    BOOST_CHECK(started_waiting);
    y.cancel();

    wc.wait(yield);
  });
}

void sleep_forever(Async yield) {
  asio::steady_timer timer(yield.get_executor());
  auto slot = yield.cancel_slot([&] { timer.cancel(); });
  while (true) {
    timer.expires_after(1s);
    timer.async_wait(yield);
  }
}

BOOST_AUTO_TEST_CASE(cancel_yield) {
  async_test([](Async yield) {
    auto exec = yield.get_executor();

    WaitCondition wc(exec);

    // Make a copy so that calling `cancel` won't cancel the main `yield`.
    auto y = yield;

    y.spawn([lock = wc.lock()](auto yield) {
      sleep_forever(yield);
      BOOST_FAIL("Unreachable");
    });

    y.cancel();
    wc.wait(yield);
    BOOST_CHECK(true);
  });
}

BOOST_AUTO_TEST_CASE(supress_cancel) {
  async_test([](Async yield) {
    Cancel cancel;
    WaitCondition wc(yield.get_executor());

    bool completed = false;
    bool cancelled = false;

    yield.spawn(cancel, [&, lock = wc.lock()](Async yield) {
      auto non_cancellable = yield.suppress_cancel();

      auto cleanup = defer([&] { cancelled = yield.is_cancelled(); });

      for (int i = 0; i < 100; ++i) {
        asio::post(non_cancellable);
      }

      completed = true;
    });

    cancel();

    unwrap(wc.wait(yield));

    BOOST_REQUIRE(completed);
    BOOST_REQUIRE(cancelled);
  });
}

// Spawns `wait` in a child coroutine using a copy of `yield` (so that
// cancelling it doesn't cancel `yield`), cancels the copy once `wait` has
// started and checks that `wait` was interrupted by `Async::Cancelled`. The
// operations started by `wait` must not be cancelled by anything other than
// the per-operation cancellation slot of `Async`. They should take long
// enough for the test to fail when they aren't cancelled.
template <class F> void check_cancels(const Async &yield, F wait) {
  auto exec = yield.get_executor();
  WaitCondition wc(exec);

  auto y = yield;

  bool started = false;
  bool cancelled = false;

  y.spawn([&, lock = wc.lock()](Async yield) {
    started = true;
    try {
      wait(yield);
    } catch (const Async::Cancelled &) {
      cancelled = true;
      throw;
    }
  });

  BOOST_REQUIRE(started);

  auto start = std::chrono::steady_clock::now();
  y.cancel();
  unwrap(wc.wait(yield));

  BOOST_CHECK(cancelled);
  BOOST_CHECK_LT(std::chrono::steady_clock::now() - start, 5s);
}

BOOST_AUTO_TEST_CASE(per_operation_cancel_timer) {
  async_test([](Async yield) {
    check_cancels(yield.with_cancellation_slot(), [](Async yield) {
      asio::steady_timer timer(yield.get_executor());
      timer.expires_after(30s);
      (void)timer.async_wait(yield);
    });
  });
}

BOOST_AUTO_TEST_CASE(per_operation_cancel_channel) {
  async_test([](Async yield) {
    asio::experimental::channel<void(sys::error_code, int)> channel(
        yield.get_executor());

    check_cancels(yield.with_cancellation_slot(),
                  [&](Async yield) { (void)channel.async_receive(yield); });
  });
}

// Operation which stores its handler type-erased in `any_completion_handler`
// (as the Ouisync bindings do) and completes only when cancelled.
template <class Token>
auto wait_for_cancel(const asio::any_io_executor &exec, Token &&token) {
  return asio::async_initiate<Token, void(sys::error_code)>(
      [exec](asio::any_completion_handler<void(sys::error_code)> handler) {
        auto slot = handler.get_cancellation_slot();
        BOOST_REQUIRE(slot.is_connected());

        auto shared = std::make_shared<decltype(handler)>(std::move(handler));

        slot.assign([exec, shared](asio::cancellation_type) {
          if (!*shared) {
            return;
          }
          asio::post(exec, [h = std::move(*shared)]() mutable {
            std::move(h)(asio::error::operation_aborted);
          });
        });
      },
      token);
}

BOOST_AUTO_TEST_CASE(per_operation_cancel_any_completion_handler) {
  async_test([](Async yield) {
    check_cancels(yield.with_cancellation_slot(), [](Async yield) {
      (void)wait_for_cancel(yield.get_executor(), yield);
    });
  });
}

// The handler passed to operations exposes the per-operation slot.
BOOST_AUTO_TEST_CASE(per_operation_cancel_handler_slot) {
  async_test([](Async yield) {
    bool connected = false;
    auto y = yield.with_cancellation_slot();

    asio::async_initiate<Async, void()>(
        [&](auto handler) {
          connected =
              asio::get_associated_cancellation_slot(handler).is_connected();
          asio::post(asio::get_associated_executor(handler),
                     std::move(handler));
        },
        y);

    BOOST_CHECK(connected);
  });
}

BOOST_AUTO_TEST_CASE(per_operation_cancel_is_disabled_by_default) {
  async_test([](Async yield) {
    std::optional<bool> connected;

    asio::async_initiate<Async, void()>(
        [&](auto handler) {
          connected =
              asio::get_associated_cancellation_slot(handler).is_connected();
          auto exec = asio::get_associated_executor(handler);
          asio::post(exec, std::move(handler));
        },
        yield);

    BOOST_REQUIRE(connected);
    BOOST_REQUIRE(!*connected);
  });
}

BOOST_AUTO_TEST_CASE(associated_cancellation_slot) {
  static_assert(std::is_same_v<asio::associated_cancellation_slot_t<Async>,
                               asio::cancellation_slot>);

  async_test([](Async yield) {
    auto y1 = yield.with_cancellation_slot();
    auto y2 = y1;

    std::optional<asio::cancellation_type> fired1;
    std::optional<asio::cancellation_type> fired2;

    auto slot1 = asio::get_associated_cancellation_slot(y1);
    BOOST_REQUIRE(slot1.is_connected());
    slot1.assign([&](asio::cancellation_type type) { fired1 = type; });

    // Moving keeps the slot working.
    auto y3 = std::move(y2);
    auto slot3 = asio::get_associated_cancellation_slot(y3);
    BOOST_REQUIRE(slot3.is_connected());
    slot3.assign([&](asio::cancellation_type type) { fired2 = type; });

    auto y4 = std::move(y3);

    // `y4` is a copy of `y1` (moved through `y3`), so cancelling it must not
    // fire `y1`'s slot.
    y4.cancel();
    BOOST_CHECK(!fired1);
    BOOST_REQUIRE(fired2);
    BOOST_CHECK(*fired2 == asio::cancellation_type::total);

    y1.cancel();
    BOOST_REQUIRE(fired1);
    BOOST_CHECK(*fired1 == asio::cancellation_type::total);
  });
}

BOOST_AUTO_TEST_CASE(associated_cancellation_slot_is_disabled_by_default) {
  async_test([](Async yield) {
    auto slot = asio::get_associated_cancellation_slot(yield);
    BOOST_REQUIRE(!slot.is_connected());
  });
}

BOOST_AUTO_TEST_CASE(cancellation_slot_enable_is_passed_to_children) {
  async_test([](Async yield) {
    auto y = yield.with_cancellation_slot();

    BOOST_REQUIRE(
        asio::get_associated_cancellation_slot(Async(y)).is_connected());
    BOOST_REQUIRE(
        asio::get_associated_cancellation_slot(y.tag("foo")).is_connected());
    BOOST_REQUIRE(asio::get_associated_cancellation_slot(y.with_trace(Trace{}))
                      .is_connected());
  });
}

// Adapters which turn the handler signature into one with a single non-error
// argument, for operations that produce a value even when they fail.
using IntChannel = asio::experimental::channel<void(sys::error_code, int)>;

BOOST_AUTO_TEST_CASE(adapters_static_return_types) {
  using Receive = decltype(std::declval<IntChannel &>().async_receive(
      asio::as_tuple(std::declval<Async>())));
  check_same<Receive, std::tuple<sys::error_code, int>>();

  using ReceiveRedirect =
      decltype(std::declval<IntChannel &>().async_receive(asio::redirect_error(
          std::declval<Async>(), std::declval<sys::error_code &>())));
  check_same<ReceiveRedirect, int>();

  BOOST_CHECK(true);
}

BOOST_AUTO_TEST_CASE(as_tuple_returns_value_and_error) {
  async_test([](Async yield) {
    IntChannel channel(yield.get_executor(), 2);
    BOOST_REQUIRE(channel.try_send(sys::error_code(), 1));
    BOOST_REQUIRE(channel.try_send(asio::error::eof, 42));

    auto [ec1, v1] = channel.async_receive(asio::as_tuple(yield));
    BOOST_CHECK(!ec1);
    BOOST_CHECK_EQUAL(v1, 1);

    auto [ec2, v2] = channel.async_receive(asio::as_tuple(yield));
    BOOST_CHECK_EQUAL(ec2, asio::error::eof);
    BOOST_CHECK_EQUAL(v2, 42);
  });
}

BOOST_AUTO_TEST_CASE(redirect_error_returns_value_and_error) {
  async_test([](Async yield) {
    IntChannel channel(yield.get_executor(), 1);
    BOOST_REQUIRE(channel.try_send(asio::error::eof, 42));

    sys::error_code ec;
    int v = channel.async_receive(asio::redirect_error(yield, ec));
    BOOST_CHECK_EQUAL(ec, asio::error::eof);
    BOOST_CHECK_EQUAL(v, 42);
  });
}

// The value is discarded and `Async::Cancelled` thrown if `Async` was
// cancelled, even if the operation completed.
BOOST_AUTO_TEST_CASE(as_tuple_cancelled_throws) {
  async_test([](Async yield) {
    IntChannel channel(yield.get_executor(), 1);
    BOOST_REQUIRE(channel.try_send(asio::error::eof, 42));

    auto y = yield;
    y.cancel();
    BOOST_CHECK_THROW(std::ignore = channel.async_receive(asio::as_tuple(y)),
                      Async::Cancelled);
  });
}

// The per-operation cancellation slot is passed through the adapters.
BOOST_AUTO_TEST_CASE(per_operation_cancel_as_tuple) {
  async_test([](Async yield) {
    IntChannel channel(yield.get_executor());
    check_cancels(yield, [&](Async yield) {
      std::ignore = channel.async_receive(asio::as_tuple(yield));
    });
  });
}

BOOST_AUTO_TEST_CASE(per_operation_cancel_redirect_error) {
  async_test([](Async yield) {
    IntChannel channel(yield.get_executor());
    check_cancels(yield, [&](Async yield) {
      sys::error_code ec;
      std::ignore = channel.async_receive(asio::redirect_error(yield, ec));
    });
  });
}
