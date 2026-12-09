#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/io_context.hpp>
#define BOOST_TEST_MODULE async_datagram_buffer
#include <boost/test/unit_test.hpp>

#include <boost/asio/error.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/network_v4.hpp>

#include "ouiservice/ouisync/buffer.h"
#include "util/async.h"
#include "util/async_test.h"
#include "util/condition_variable.h"
#include "util/random.h"
#include "util/unwrap.h"

using namespace ouinet;
namespace asio = boost::asio;

struct Datagram {
  asio::ip::udp::endpoint ep;
  std::string data;

  bool operator==(const Datagram &) const = default;
  bool operator!=(const Datagram &) const = default;
};

std::ostream &operator<<(std::ostream &os, const Datagram &d) {
  return os << "(" << d.ep << ", " << d.data << ")";
}

BOOST_AUTO_TEST_CASE(sanity) {
  async_test([](Async yield) {
    size_t count = 1000;

    std::vector<Datagram> sent;
    std::vector<Datagram> received;

    ouisync_service::detail::AsyncDatagramBuffer buffer(yield.get_executor(),
                                                        32 * 1024);

    ConditionVariable cv(yield.get_executor());
    bool send_done = false;
    bool recv_done = false;

    // sender
    yield.spawn([&](Async yield) {
      for (int i = 0; i < count; ++i) {
        asio::ip::udp::endpoint ep(
            asio::ip::address_v4(util::random::number<uint32_t>()),
            util::random::number<uint16_t>());

        size_t size = util::random::number<size_t>(32, 512);
        auto data = util::random::printable_ascii(size);

        unwrap(buffer.async_push(asio::buffer(data), ep, yield));

        sent.push_back({ep, std::move(data)});
      }

      buffer.close();

      send_done = true;
      cv.notify();
    });

    // receiver
    yield.spawn([&](Async yield) {
      while (true) {
        std::string data;
        asio::ip::udp::endpoint ep;

        data.resize(1024);
        auto n = buffer.async_pop(asio::buffer(data), ep, yield);
        if (!n) {
          break;
        }

        data.resize(*n);
        received.push_back({ep, std::move(data)});
      }

      recv_done = true;
      cv.notify();
    });

    while (!send_done || !recv_done) {
      unwrap(cv.wait(yield));
    }

    BOOST_REQUIRE_EQUAL_COLLECTIONS(sent.begin(), sent.end(), received.begin(),
                                    received.end());
  });
}

BOOST_AUTO_TEST_CASE(cancellation) {
  asio::io_context ctx;

  ouisync_service::detail::AsyncDatagramBuffer buffer(ctx.get_executor(), 32);

  std::vector<uint8_t> data(16, 0);
  asio::ip::udp::endpoint ep;

  asio::cancellation_signal signal;

  bool done = false;

  buffer.async_pop(
      asio::buffer(data), ep,
      asio::bind_cancellation_slot(
          signal.slot(), [&](boost::system::error_code ec, size_t size) {
            BOOST_REQUIRE_EQUAL(ec, asio::error::operation_aborted);
            BOOST_REQUIRE_EQUAL(size, 0);
            done = true;
          }));

  asio::post(ctx, [&] { signal.emit(asio::cancellation_type::total); });

  ctx.run();

  BOOST_REQUIRE(done);
}

enum class Op { push, pop };

// Starts a push and a pop that both stay pending: the pop because the buffer is
// empty and the push because the datagram is larger than the buffer capacity.
// Then cancels only the given one (using `cancel_push` or `cancel_pop`) and
// checks the other one remains pending.
static void test_cancel_one_side(Op op) {
  asio::io_context ctx;

  ouisync_service::detail::AsyncDatagramBuffer buffer(ctx.get_executor(), 32);

  std::vector<uint8_t> push_data(33, 0);
  std::vector<uint8_t> pop_data(33, 0);
  asio::ip::udp::endpoint push_ep;
  asio::ip::udp::endpoint pop_ep;

  std::optional<boost::system::error_code> push_ec;
  std::optional<boost::system::error_code> pop_ec;

  buffer.async_push(asio::buffer(push_data), push_ep,
                    [&](boost::system::error_code ec, size_t) { push_ec = ec; });
  buffer.async_pop(asio::buffer(pop_data), pop_ep,
                   [&](boost::system::error_code ec, size_t) { pop_ec = ec; });

  ctx.poll();
  BOOST_REQUIRE(!push_ec);
  BOOST_REQUIRE(!pop_ec);

  switch (op) {
  case Op::push:
    buffer.cancel_push();
    break;
  case Op::pop:
    buffer.cancel_pop();
    break;
  }

  ctx.poll();

  auto &cancelled_ec = op == Op::push ? push_ec : pop_ec;
  auto &pending_ec = op == Op::push ? pop_ec : push_ec;

  BOOST_REQUIRE(cancelled_ec);
  BOOST_REQUIRE_EQUAL(*cancelled_ec, asio::error::operation_aborted);
  BOOST_REQUIRE(!pending_ec);

  // Clean up the remaining operation.
  buffer.cancel();
  ctx.run();

  BOOST_REQUIRE(pending_ec);
  BOOST_REQUIRE_EQUAL(*pending_ec, asio::error::operation_aborted);
}

BOOST_AUTO_TEST_CASE(cancel_push_only) { test_cancel_one_side(Op::push); }

BOOST_AUTO_TEST_CASE(cancel_pop_only) { test_cancel_one_side(Op::pop); }
