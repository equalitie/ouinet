#include "i2p_tracker_server.h"
#include "async_sleep.h"
#include "bittorrent/bencoding.h"
#include "logger.h"
#include "task.h"
#include "util/async.h"
#include "util/str.h"
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/url/parse.hpp>
#include <map>
#include <set>

namespace ouinet {

using namespace std::chrono_literals;

namespace {

using bittorrent::BencodedMap;

// Raw bytes of an infohash (20 bytes) and of a destination hash (32 bytes)
using InfoHash = std::string;
using DestHash = std::string;

// The `ip` parameter is the peer's destination (usually b64) with ".i2p"
// appended.
std::optional<DestHash> parse_ip_param(std::string_view ip) {
  static constexpr std::string_view suffix = ".i2p";
  if (ip.ends_with(suffix))
    ip.remove_suffix(suffix.size());
  auto addr = I2pAddress::parse(ip);
  if (!addr)
    return {};
  auto bytes = addr->to_b32().to_binary();
  if (!bytes)
    return {};
  return DestHash(bytes->begin(), bytes->end());
}

} // namespace

struct I2pTrackerServer::Impl {
  I2pSession session;
  Cancel cancel;
  std::map<InfoHash, std::set<DestHash>> swarms;

  Impl(I2pSession session) : session(std::move(session)) {}

  using Request = http::request<http::empty_body>;
  using Response = http::response<http::string_body>;

  // Plain text summary of the swarms, like the status page of real trackers.
  Response status(const Request &req) const {
    size_t peer_count = 0;
    for (auto &[info_hash, swarm] : swarms)
      peer_count += swarm.size();

    Response res{http::status::ok, req.version()};
    res.set(http::field::content_type, "text/plain");
    res.body() = util::str("swarms: ", swarms.size(), "\npeers: ", peer_count,
                           "\n");
    res.prepare_payload();
    return res;
  }

  Response handle(const Request &req) {
    auto bad_request = [&](std::string_view reason) {
      LOG_DEBUG("I2pTrackerServer: Bad request (", reason, "): ",
                req.target());
      Response res{http::status::bad_request, req.version()};
      res.body() = reason;
      res.prepare_payload();
      return res;
    };

    auto url = boost::urls::parse_origin_form(req.target());
    if (!url)
      return bad_request("invalid target");
    if (url->path() == "/")
      return status(req);
    if (url->path() != "/a")
      return bad_request("unknown path");

    auto params = url->params();

    auto get = [&](std::string_view key) -> std::optional<std::string> {
      auto it = params.find(key);
      if (it == params.end())
        return {};
      return (*it).value;
    };

    auto info_hash = get("info_hash");
    if (!info_hash || info_hash->size() != 20)
      return bad_request("invalid info_hash");

    auto ip = get("ip");
    auto dest = ip ? parse_ip_param(*ip) : std::nullopt;
    if (!dest)
      return bad_request("invalid ip");

    size_t numwant = 50;
    if (auto v = get("numwant")) {
      try {
        numwant = std::stoul(*v);
      } catch (...) {
        return bad_request("invalid numwant");
      }
    }

    auto &swarm = swarms[*info_hash];

    // The peer list doesn't include the requesting peer.
    std::string peers;
    for (auto &peer : swarm) {
      if (peers.size() / I2pAddress::B32::BYTE_SIZE >= numwant)
        break;
      if (peer != *dest)
        peers += peer;
    }

    if (get("event") == "stopped") {
      swarm.erase(*dest);
      if (swarm.empty())
        swarms.erase(*info_hash);
    } else {
      swarm.insert(*dest);
    }

    Response res{http::status::ok, req.version()};
    res.set(http::field::content_type, "text/plain");
    res.body() = bittorrent::bencoding_encode(
        BencodedMap{{"interval", int64_t(600)}, {"peers", peers}});
    res.prepare_payload();
    return res;
  }

  void serve(asio::ip::tcp::socket socket, Async yield) {
    auto slot = yield.cancel_slot([&] {
      if (socket.is_open())
        socket.close();
    });

    beast::flat_buffer buffer;
    Request req;

    if (auto r = http::async_read(socket, buffer, req, yield); !r) {
      LOG_DEBUG("I2pTrackerServer: Failed to read request: ", r.error());
      return;
    }

    auto res = handle(req);
    res.keep_alive(false);

    if (auto r = http::async_write(socket, res, yield); !r) {
      LOG_DEBUG("I2pTrackerServer: Failed to write response: ", r.error());
    }
  }
};

// static
std::expected<I2pTrackerServer, I2pSession::Error::Create>
I2pTrackerServer::start(asio::ip::tcp::endpoint sam_endpoint, Async yield) {
  auto session = I2pSession::create(sam_endpoint, yield);
  if (!session)
    return std::unexpected(std::move(session.error()));

  auto impl = std::make_shared<Impl>(std::move(*session));
  auto trace = yield.trace().tag("tracker");

  task::spawn_detached(
      yield.get_executor(),
      [impl, trace](asio::yield_context y) {
        Async yield(y, impl->cancel, trace);

        while (!yield.is_cancelled()) {
          auto socket = impl->session.accept(yield);

          if (!socket) {
            LOG_DEBUG(trace, " Accept failed: ", socket.error());
            // Don't spin if the session is broken
            async_sleep(1s, yield);
            continue;
          }

          yield.spawn([impl, socket = std::move(*socket)](
                          Async yield) mutable {
            impl->serve(std::move(socket), yield);
          });
        }
      },
      trace);

  return I2pTrackerServer(std::move(impl));
}

I2pAddress::B32 I2pTrackerServer::address() const {
  return _impl->session.local_addr().to_b32();
}

I2pTrackerServer::~I2pTrackerServer() {
  if (_impl)
    _impl->cancel();
}

} // namespace ouinet
