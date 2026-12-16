#pragma once

#include "../async_sleep.h"
#include "../logger.h"
#include "../namespaces.h"
#include "../task.h"
#include "../util/async.h"
#include "../util/condition_variable.h"
#include "asio_utp/udp_multiplexer.hpp"
#include "rate_counter.h"
#include <boost/asio/buffer.hpp>
#include <boost/utility/string_view.hpp>
#include <expected>
#include <iostream>
#include <list>

namespace ouinet {
namespace bittorrent {

/*
 * `tx_rate_limit` is set by default for TX to 500K bits/sec.
 * TODO: Expose it as a config value named `udp-mux-tx-limit`
 */
constexpr auto tx_limit = static_cast<float>(500 * 1000) / 8;

class RateLimiter {
public:
  RateLimiter(const AsioExecutor &, RateCounter &, uint32_t limit);

  // Waits until the rate measured by the counter is back within the limit.
  // Throws `Async::Cancelled` if `yield` gets cancelled.
  [[nodiscard]]
  inline std::expected<void, sys::error_code>
  maintain_max_rate_bytes_per_sec(Async yield);

private:
  RateCounter &_counter;
  asio::steady_timer _timer;
  uint32_t _limit;
};

class UdpMultiplexer {
private:
  using udp = asio::ip::udp;

  using IntrusiveHook = boost::intrusive::list_base_hook<
      boost::intrusive::link_mode<boost::intrusive::auto_unlink>>;

  template <class T>
  using IntrusiveList =
      boost::intrusive::list<T, boost::intrusive::constant_time_size<false>>;

  struct SendEntry {
    std::string message;
    udp::endpoint to;
    std::shared_ptr<sys::error_code> return_ec;
    Cancel sent_signal;
  };

  struct RecvEntry : IntrusiveHook {
    std::function<void(sys::error_code, boost::string_view, udp::endpoint)>
        handler;
  };

public:
  UdpMultiplexer(asio_utp::udp_multiplexer &&, uint32_t);

  AsioExecutor get_executor();

  std::expected<void, sys::error_code>
  send(std::string &&message, const udp::endpoint &to, Async yield);

  // NOTE: The pointer inside the returned string_view is guaranteed to
  // be valid only until the next coroutine based async IO call or until
  // the coroutine that runs this function exits (whichever comes first).
  std::expected<boost::string_view, sys::error_code>
  receive(udp::endpoint &from, Async yield);

  udp::endpoint local_endpoint() const { return _socket.local_endpoint(); }

  ~UdpMultiplexer();

  bool is_v4() const { return _socket.local_endpoint().address().is_v4(); }
  bool is_v6() const { return _socket.local_endpoint().address().is_v6(); }

  const asio_utp::udp_multiplexer &socket() const { return _socket; }

private:
  static boost::asio::const_buffer buffer(const std::string &s) {
    return boost::asio::buffer(const_cast<const char *>(s.data()), s.size());
  }

private:
  asio_utp::udp_multiplexer _socket;
  std::list<SendEntry> _send_queue;
  ConditionVariable _send_queue_nonempty;
  IntrusiveList<RecvEntry> _receive_queue;
  Cancel _terminate_signal;
  RateCounter _rc_rx;
  RateCounter _rc_tx;
  RateLimiter _tx_rate_limiter;
  RateLimiter _rx_rate_limiter;
  float sent = 0;
  float recv = 0;
};

inline UdpMultiplexer::UdpMultiplexer(asio_utp::udp_multiplexer &&s,
                                      const uint32_t rx_limit = 0)
    : _socket(std::move(s)), _send_queue_nonempty(_socket.get_executor()),
      _tx_rate_limiter(_socket.get_executor(), _rc_tx, tx_limit),
      _rx_rate_limiter(_socket.get_executor(), _rc_rx, rx_limit) {
  assert(_socket.is_open());

  LOG_INFO("BT is operating on endpoint: UDP:", _socket.local_endpoint());

#if 0
    task::spawn_detached(get_executor(), [this] (asio::yield_context yield) {
            using namespace std::chrono;
            using std::cerr;

            Cancel cancel(_terminate_signal);

            auto print_rate = [](float r) {
                if      (r >= 1000000) cerr << (r / 1000000) << " MiB/s";
                else if (r >= 1000)    cerr << (r / 1000)    << " KiB/s";
                else                   cerr << (r)           << " B/s";
            };

            while (true) {
                sys::error_code ec;
                async_sleep(seconds(1), cancel, yield[ec]);
                if (cancel) return;

                cerr << "Current BT rate ";

                cerr << "rx: ";
                print_rate(_rc_rx.rate());
                cerr << " (" << recv << ")" ;
                cerr << " receive_queue size: " << _receive_queue.size();
                cerr << " rx_limit: " << _rx_limit;

                cerr << " tx: ";
                print_rate(_rc_tx.rate());
                cerr << " (" << sent << ")";
                cerr << " send_queue size: " << _send_queue.size();

                cerr << "\n";
                sent = 0;
                recv = 0;
            }
    });
#endif

  // The loops below run until `_terminate_signal` fires (in the destructor).
  // From then on, every operation started with `yield` throws
  // `Async::Cancelled` as soon as it completes, so they never touch `this`
  // after it's destroyed.

  // Wait for messages from Ouinet DHT code, then send them over UDP to peers.
  task::spawn_detached(get_executor(), [this](asio::yield_context y) {
    Async yield(y, Cancel(_terminate_signal));

    while (true) {
      if (_send_queue.empty()) {
        std::ignore = _send_queue_nonempty.wait(yield);
        continue;
      }

      auto entry = _send_queue.begin();

      auto result =
          _socket.async_send_to(buffer(entry->message), entry->to, yield);

      sys::error_code ec;

      if (result) {
        sent += entry->message.size();
        _rc_tx.update(entry->message.size());
        if (auto r = _tx_rate_limiter.maintain_max_rate_bytes_per_sec(yield);
            !r) {
          break;
        }
      } else {
        ec = result.error();
      }

      *entry->return_ec = ec;
      entry->sent_signal();
      _send_queue.erase(entry);
    }
  });

  // Receive UDP packets from peers, then send them to Ouinet DHT code.
  task::spawn_detached(get_executor(), [this](asio::yield_context y) {
    Async yield(y, Cancel(_terminate_signal));

    std::vector<uint8_t> buf;
    udp::endpoint from;

    buf.resize(65536);

    while (true) {
      auto size = _socket.async_receive_from(asio::buffer(buf), from, yield);

      if (!size) {
        // Errors on UDP sockets are not fatal (e.g., ICMP port unreachable
        // replies to a previous datagram), so just keep receiving.
        continue;
      }

      _rc_rx.update(*size);
      recv += *size;
      if (auto r = _rx_rate_limiter.maintain_max_rate_bytes_per_sec(yield);
          !r) {
        return;
      }

      for (auto &entry : std::move(_receive_queue)) {
        entry.handler(sys::error_code(),
                      boost::string_view((char *)&buf[0], *size), from);
      }
    }
  });
}

inline UdpMultiplexer::~UdpMultiplexer() {
  _terminate_signal();

  sys::error_code ec;
  _socket.close(ec);
}

inline std::expected<void, sys::error_code>
UdpMultiplexer::send(std::string &&message, const udp::endpoint &to,
                     Async yield) {
  ConditionVariable condition(get_executor());

  auto ec = std::make_shared<sys::error_code>();

  _send_queue.emplace_back();
  _send_queue.back().message = std::move(message);
  _send_queue.back().to = to;
  _send_queue.back().return_ec = ec;

  auto sent_slot =
      _send_queue.back().sent_signal.connect([&]() { condition.notify(); });

  auto terminated = _terminate_signal.connect([&] { condition.notify(); });

  _send_queue_nonempty.notify();

  // Throws `Async::Cancelled` if `yield` gets cancelled.
  if (auto r = condition.wait(yield); !r) {
    return r;
  }

  if (terminated) {
    return std::unexpected(asio::error::operation_aborted);
  }

  if (*ec) {
    return std::unexpected(*ec);
  }

  return {};
}

inline std::expected<boost::string_view, sys::error_code>
UdpMultiplexer::receive(udp::endpoint &from, Async yield) {
  ConditionVariable condition(get_executor());

  sys::error_code ec;
  boost::string_view buffer;

  RecvEntry recv_entry;
  recv_entry.handler = [&](sys::error_code ec_, boost::string_view buffer_,
                           udp::endpoint from_) {
    ec = ec_;
    buffer = buffer_;
    from = from_;
    condition.notify();
  };
  _receive_queue.push_back(recv_entry);

  auto terminated = _terminate_signal.connect([&] { condition.notify(); });

  // Throws `Async::Cancelled` if `yield` gets cancelled.
  if (auto r = condition.wait(yield); !r) {
    return std::unexpected(r.error());
  }

  if (terminated) {
    return std::unexpected(asio::error::operation_aborted);
  }

  if (ec) {
    return std::unexpected(ec);
  }

  return buffer;
}

inline AsioExecutor UdpMultiplexer::get_executor() {
  return _socket.get_executor();
}

inline RateLimiter::RateLimiter(const AsioExecutor &executor,
                                RateCounter &counter, const uint32_t limit)
    : _counter(counter), _timer(executor), _limit(limit) {}

inline std::expected<void, sys::error_code>
RateLimiter::maintain_max_rate_bytes_per_sec(Async yield) {
  if (yield.is_cancelled())
    throw Async::Cancelled();

  const auto current_rate = _counter.rate();
  const auto max_rate = static_cast<float>(_limit);
  if (max_rate == 0 || current_rate <= max_rate)
    return {};

  const float delay_sec = current_rate / max_rate - 1;
  const auto delay =
      std::chrono::milliseconds(static_cast<int>(delay_sec * 1000));

  _timer.expires_after(delay);
  return _timer.async_wait(yield);
}

} // namespace bittorrent
} // namespace ouinet
