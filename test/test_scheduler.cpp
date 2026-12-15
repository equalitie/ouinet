#define BOOST_TEST_MODULE blocker
#include <boost/test/unit_test.hpp>

#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/spawn.hpp>
#include <boost/asio/steady_timer.hpp>
#include <defer.h>
#include <iostream>
#include <namespaces.h>
#include <task.h>
#include <util/scheduler.h>

BOOST_AUTO_TEST_SUITE(ouinet_scheduler)

using namespace std;
using namespace ouinet;
using namespace chrono;
using Timer = boost::asio::steady_timer;
using Clock = chrono::steady_clock;

int millis_since(Clock::time_point start) {
  auto end = Clock::now();
  return duration_cast<milliseconds>(end - start).count();
}

BOOST_AUTO_TEST_CASE(test_scheduler) {
  asio::io_context ctx;
  auto exec = ctx.get_executor();

  std::srand(time(0));

  Scheduler scheduler(ctx, (std::rand() % 8) + 2);

  unsigned run_count = 0;

  for (unsigned i = 0; i < 20; ++i) {
    task::spawn_detached(exec, [&exec, &scheduler, &run_count](auto yield) {
      asio::post(exec, yield);

      auto slot = scheduler.wait_for_slot(Async(yield));
      BOOST_REQUIRE(slot);

      ++run_count;
      auto on_exit = defer([&] { --run_count; });

      BOOST_REQUIRE(run_count <= scheduler.max_running_jobs());

      Timer timer(exec);
      timer.expires_after(chrono::milliseconds(std::rand() % 500));
      sys::error_code ec;
      timer.async_wait(yield[ec]);

      BOOST_REQUIRE(!ec);
    });
  }

  ctx.run();
}

BOOST_AUTO_TEST_CASE(test_scheduler_cancel) {
  asio::io_context ctx;
  auto exec = ctx.get_executor();

  Scheduler scheduler(exec, 0);
  bool done = false;

  task::spawn_detached(exec, [&exec, &scheduler, &done](auto yield) {
    Cancel cancel;
    task::spawn_detached(exec, [&exec, &cancel](auto yield) {
      asio::post(exec, yield);
      cancel();
    });
    BOOST_REQUIRE_THROW(std::ignore =
                            scheduler.wait_for_slot(Async(yield, cancel)),
                        Async::Cancelled);
    BOOST_REQUIRE_EQUAL(scheduler.waiter_count(), 0);
    done = true;
  });

  ctx.run();
  BOOST_REQUIRE(done);
}

BOOST_AUTO_TEST_CASE(test_scheduler_destroy_mid_run) {
  asio::io_context ctx;
  auto exec = ctx.get_executor();

  auto scheduler = make_unique<Scheduler>(exec, 0);

  task::spawn_detached(exec, [&exec, &scheduler](auto yield) {
    task::spawn_detached(exec, [&exec, &scheduler](auto yield) {
      asio::post(exec, yield);
      scheduler.reset();
    });

    auto slot = scheduler->wait_for_slot(Async(yield));
    BOOST_REQUIRE(!slot);
    BOOST_REQUIRE_EQUAL(slot.error(), asio::error::operation_aborted);
  });

  ctx.run();
}

BOOST_AUTO_TEST_SUITE_END()
