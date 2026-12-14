#include "dht.h"

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/experimental/channel_error.hpp>
#include <chrono>
#include <ouisync.hpp>

#include "async_sleep.h"
#include "logger.h"
#include "ouiservice/ouisync/socket.h" // parse_quic_endpoint
#include "util/condition_variable.h"

namespace ouinet::ouisync_service {

using UdpEndpoint = OuisyncDht::UdpEndpoint;
using Executor = OuisyncDht::Executor;

// How long to wait before retrying a failed `pin_dht`.
static constexpr auto startup_retry_delay = std::chrono::seconds(5);

// State shared between `OuisyncDht` and the coroutines it spawns, so that the
// coroutines remain valid even after the `OuisyncDht` has been destroyed.
struct OuisyncDht::State {
  Executor exec;
  std::weak_ptr<ouisync::Session> session;
  Trace trace;

  // Fired when the `OuisyncDht` is destroyed. Stops `start` and cancels the
  // calls in progress.
  Cancel cancel;

  bool ready = false;
  ConditionVariable ready_cv;

  std::vector<asio_utp::udp_multiplexer> sockets;

  State(Executor exec, std::weak_ptr<ouisync::Session> session,
        std::vector<asio_utp::udp_multiplexer> sockets, Trace trace)
      : exec(exec), session(std::move(session)), trace(std::move(trace)),
        ready_cv(exec), sockets(std::move(sockets)) {}

  // Pins the Ouisync DHT, retrying on failure until it succeeds, the session
  // is gone or the DHT is destroyed.
  void start(Async yield) {
    while (true) {
      auto session = this->session.lock();
      if (!session) {
        LOG_WARN(trace, " Ouisync session is gone, giving up");
        return;
      }

      auto r = session->pin_dht(yield);
      if (r) {
        ready = true;
        ready_cv.notify();
        return;
      }

      LOG_WARN(
          trace, " Failed to pin Ouisync DHT: ", r.error().message(),
          ", retrying in ",
          std::chrono::duration_cast<std::chrono::seconds>(startup_retry_delay)
              .count(),
          "s");

      // Don't keep the session alive while sleeping.
      session.reset();
      async_sleep(startup_retry_delay, yield);
    }
  }

  // Note: the `OuisyncDht` may be destroyed while this (or `lookup`) is in
  // progress, for example when it's owned by the object whose coroutine called
  // this. The callers (see below) therefore hold a reference to this `State`
  // for the duration of the call, and the destruction cancels the call.
  void wait_ready(Async yield) {
    auto destroyed = cancel.connect([&] { yield.cancel(); });

    while (!ready) {
      std::ignore = ready_cv.wait(yield);
    }
  }

  // Performs one round of DHT lookup (and announce if `announce` is true).
  std::expected<std::set<UdpEndpoint>, sys::error_code>
  lookup(bittorrent::NodeID infohash, bool announce, Async yield) {
    wait_ready(yield);

    auto destroyed = cancel.connect([&] { yield.cancel(); });

    auto session = this->session.lock();
    if (!session) {
      return std::unexpected(asio::error::not_connected);
    }

    auto subscription = session->dht_lookup(infohash.to_hex(), announce);
    // Don't keep the session alive while waiting (the subscription keeps the
    // connection to the service alive on its own).
    session.reset();

    // `Async` cancellation doesn't interrupt asio operations by itself, so
    // forward it to the receive below through a per-operation cancellation
    // slot.
    asio::cancellation_signal cancel_receive;
    auto cancelled = yield.cancel_slot(
        [&] { cancel_receive.emit(asio::cancellation_type::terminal); });

    std::set<UdpEndpoint> endpoints;

    while (true) {
      // Throws `Async::Cancelled` if cancelled. The subscription is then
      // destroyed, which unsubscribes from the lookup.
      auto addr = subscription.async_receive(
          asio::bind_cancellation_slot(cancel_receive.slot(), yield));

      if (!addr) {
        // The stream ends when the lookup round ends.
        if (addr.error() == asio::experimental::error::channel_closed) {
          break;
        }

        return std::unexpected(addr.error());
      }

      // Ouisync DHT only yields QUIC addresses (they share the UDP socket with
      // the DHT). Skip anything else.
      if (auto ep = parse_quic_endpoint(*addr)) {
        endpoints.insert(*ep);
      }
    }

    return endpoints;
  }
};

OuisyncDht::OuisyncDht(Executor exec, std::weak_ptr<ouisync::Session> session,
                       std::vector<asio_utp::udp_multiplexer> sockets,
                       Trace trace)
    : _state(std::make_shared<State>(std::move(exec), std::move(session),
                                     std::move(sockets), std::move(trace))) {
  spawn_detached(_state->exec, _state->cancel, _state->trace.tag("start"),
                 [state = _state](Async yield) { state->start(yield); });
}

// Note: doesn't unpin the Ouisync DHT because the pin is shared by all clients
// of the Ouisync service.
OuisyncDht::~OuisyncDht() {
  _state->cancel();
  _state->sockets.clear();
}

Promise<UdpEndpoint>::Future
OuisyncDht::add_endpoint(asio_utp::udp_multiplexer mux) {
  return Promise<UdpEndpoint>::Future::make_ready(mux.local_endpoint());
}

std::vector<asio_utp::udp_multiplexer> OuisyncDht::sockets() const {
  return _state->sockets;
}

std::expected<std::set<UdpEndpoint>, sys::error_code>
OuisyncDht::tracker_announce(bittorrent::NodeID infohash, Async yield) {
  auto state = _state;
  return state->lookup(infohash, true, yield);
}

std::expected<std::set<UdpEndpoint>, sys::error_code>
OuisyncDht::tracker_get_peers(bittorrent::NodeID infohash, Async yield) {
  auto state = _state;
  return state->lookup(infohash, false, yield);
}

Executor OuisyncDht::get_executor() { return _state->exec; }

bool OuisyncDht::all_ready() const { return _state->ready; }

bool OuisyncDht::is_bootstrapped() const { return _state->ready; }

void OuisyncDht::wait_all_ready(Async yield) {
  auto state = _state;
  state->wait_ready(yield);
}

} // namespace ouinet::ouisync_service
