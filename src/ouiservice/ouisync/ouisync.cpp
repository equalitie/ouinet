#include "ouisync.h"
#include "cache/http_store.h"
#include "cache/resource.h"
#include "error.h"
#include "generic_stream.h"
#include "http_util.h"
#include "ouiservice/ouisync/dht.h"
#include "ouiservice/ouisync/socket.h"
#include "ouisync/error.hpp"
#include "util/async.h"
#include "util/debug.h"
#include "util/executor.h"
#include "util/keep_alive.h"
#include "util/url.h"
#include <boost/asio/error.hpp>
#include <boost/beast/http/vector_body.hpp>
#include <boost/filesystem/path.hpp>
#include <expected>
#include <iterator>
#include <optional>
#include <ouisync.hpp>
#include <ouisync/file_stream.hpp>
#include <ouisync/service.hpp>

namespace ouinet::ouisync_service {

using ouisync::File;
using ouisync::FileStream;
using ouisync::Repository;
using ouisync::Session;
using ouisync::ShareToken;

// TODO: Set through cmd args as these may differ in tests and in production
static const bool SYNC_ENABLED = true;
static const bool DHT_ENABLED = true;
static const bool PEX_ENABLED = true;

template <class V> V unwrap(std::expected<V, sys::error_code> exp) {
  if (!exp.has_value()) {
    throw sys::system_error(exp.error());
  }
  return std::move(*exp);
}

void unwrap(std::expected<void, sys::error_code> exp) {
  if (!exp.has_value()) {
    throw sys::system_error(exp.error());
  }
}

void unwrap(sys::error_code ec) {
  if (ec)
    throw sys::system_error(ec);
}

static Repository open_or_create_repo(Session &session, std::string_view name,
                                      const ShareToken &token, Async yield) {
  // TODO: The session should use std::string_view.
  std::string name_str(name);

  try {
    return unwrap(session.create_repository(name_str, {}, {}, token,
                                            SYNC_ENABLED, DHT_ENABLED,
                                            PEX_ENABLED, yield));
  } catch (const sys::system_error &e) {
    if (e.code() != ouisync::error::Service::already_exists) {
      throw;
    }
    // TODO: Check the returned repo corresponds to the `token`.
    return unwrap(session.find_repository(name_str, yield));
  }
}

void set_repo_defaults(Repository &repo, bool can_mount, Async yield) {
  if (can_mount) {
    unwrap(repo.mount(yield));
  }

  unwrap(repo.set_sync_enabled(true, yield));
  unwrap(repo.set_pex_enabled(true, yield));
}

File open_file(Repository &repo, std::string const &path, Async yield) {
  auto sub = repo.subscribe();
  bool is_fully_loaded = false;

  while (true) {
    auto file = repo.open_file(path, std::nullopt, yield);
    if (file.has_value())
      return std::move(*file);

    if (is_fully_loaded) {
      throw sys::system_error(file.error());
    }

    // We get STORE_ERROR when the file is there but its first block
    // has not yet been downloaded.
    if (file.error() != ouisync::error::Service::not_found &&
        file.error() != ouisync::error::Service::store_error) {
      throw sys::system_error(file.error());
    }

    auto progress = unwrap(repo.get_sync_progress(yield));

    // If `progress.total == 0`, then the repo has been imported but no
    // syncing happened yet. Otherwise if `progress.total !=
    // progress.value` then the repos hasn't synced fully yet and new
    // data may still arrive.
    if (progress.total != 0 && progress.total == progress.value) {
      // Since `total == value` could have happened after
      // `open_file`, we try one more time.
      is_fully_loaded = true;
      continue;
    }

    unwrap(sub.async_receive(yield));
  }
}

FileStream open_stream(Repository &repo, const std::string &path, Async yield) {
  auto file = open_file(repo, path, yield);
  return unwrap(FileStream::init(std::move(file), yield));
}

struct Ouisync::Impl {
  using Sites = std::map<std::string, std::shared_ptr<ouisync::Repository>>;

  ouisync::Service service;
  // Shared so that `OuisyncDht` can hold a weak reference to it.
  std::shared_ptr<ouisync::Session> session;
  std::optional<ouisync::Repository> page_index;
  Sites sites;
  bool can_mount; // Whether Ouisync was compiled with mount support

  // Opened lazily by `Ouisync::network_sockets`.
  std::optional<std::vector<asio_utp::udp_multiplexer>> sockets = {};
  bool sockets_opening = false;

  std::shared_ptr<Repository> resolve(std::string repo_name, Async yield) {
    assert(page_index);

    auto repo_i = sites.find(repo_name);
    if (repo_i != sites.end()) {
      return repo_i->second;
    }

    auto file = open_file(page_index.value(), std::string("/") + repo_name,
                          yield.tag("open_file"));
    auto len = unwrap(file.get_length(yield));
    auto token_vec = unwrap(file.read(0, len, yield));
    auto token = ShareToken{std::string(token_vec.begin(), token_vec.end())};

    auto repo = open_or_create_repo(*session, repo_name, token, yield);
    set_repo_defaults(repo, can_mount, yield);
    auto repo_ptr = std::make_shared<Repository>(std::move(repo));

    sites[std::move(repo_name)] = repo_ptr;

    return repo_ptr;
  }
};

Ouisync::Ouisync(const util::AsioExecutor &exec, fs::path service_dir,
                 std::string page_index_token,
                 std::vector<asio::ip::udp::endpoint> bind)
    : _service_dir(std::move(service_dir)), _store_dir(_service_dir / "store"),
      _mount_dir(_service_dir / "mount"), _bind(std::move(bind)),
      _page_index_token(std::move(page_index_token)), _impl_cv(exec),
      _sockets_cv(exec) {
  if (_bind.empty()) {
    _bind.push_back({boost::asio::ip::address_v4::any(), 0});
    _bind.push_back({boost::asio::ip::address_v6::any(), 0});
  }

  fs::create_directories(_store_dir);
  fs::create_directories(_mount_dir);
}

sys::error_code Ouisync::start(Async yield) {
  try {
    ouisync::Service service(yield.get_executor());
    unwrap(
        service.start(_service_dir, util::str(yield.trace()).c_str(), yield));

    auto session = unwrap(
        ouisync::Session::connect(yield.get_executor(), _service_dir, yield));

    std::vector<std::string> bind_strs;
    std::transform(_bind.begin(), _bind.end(), std::back_inserter(bind_strs),
                   [](auto ep) { return util::str("quic/", ep); });
    unwrap(session.bind_network(bind_strs, yield));
    unwrap(session.set_local_discovery_enabled(true, yield));

    unwrap(session.set_store_dirs({_store_dir.string()}, yield));
    auto mount_r = session.set_mount_root(_mount_dir.string(), yield);

    std::optional<ouisync::Repository> page_index;
    if (!_page_index_token.empty()) {
      page_index = open_or_create_repo(session, "page_index",
                                       ShareToken{_page_index_token}, yield);
      set_repo_defaults(page_index.value(), mount_r.has_value(), yield);
    }

    _impl = std::make_shared<Impl>(
        Impl{std::move(service),
             std::make_shared<ouisync::Session>(std::move(session)),
             std::move(page_index),
             {},
             mount_r.has_value()});
    _impl_cv.notify();

    return sys::error_code();
  } catch (sys::system_error const &e) {
    LOG_WARN(yield, " Ouisync::start exception: ", e.what());
    return e.code();
  }
}

static bool has_body(http::response_header<> const &hdr) {
  auto i = hdr.find("X-Ouinet-Data-Size");
  if (i == hdr.end()) {
    return false;
  }
  // TODO: Parse integer
  if (i->value() == "0") {
    return false;
  }
  return true;
}

static bool has_sigs(http::response_header<> const &hdr) {
  auto i = hdr.find("X-Ouinet-Data-Size");
  if (i == hdr.end()) {
    return false;
  }
  return true;
}

std::expected<ouinet::Session, sys::error_code>
Ouisync::load(const CacheOuisyncRetrieveRequest &rq, Async yield) {
  try {
    if (!_impl) {
      LOG_DEBUG(yield, " Ouisync not initialized");
      throw_error(asio::error::not_connected);
    }

    if (!_impl->page_index) {
      LOG_DEBUG(yield, " Ouisync page index repository not configured");
      throw_error(asio::error::not_connected);
    }

    auto repo = _impl->resolve(rq.dht_group(), yield.tag("resolve"));

    fs::path path =
        cache::path_from_resource_id(cache::root_fname, rq.resource_id());

    using Reader = ouinet::cache::GenericResourceReader<FileStream>;

    auto head_file =
        open_stream(*repo, (path / cache::head_fname).string(), yield);

    auto head = unwrap(Reader::read_signed_head(head_file, yield));

    unwrap(head_file.close(yield));

    std::optional<FileStream> sigs_file, body_file;

    if (has_sigs(head)) {
      sigs_file.emplace(
          open_stream(*repo, (path / cache::sigs_fname).string(), yield));
    } else {
      sigs_file.emplace(FileStream{});
    }

    if (has_body(head)) {
      body_file.emplace(
          open_stream(*repo, (path / cache::body_fname).string(), yield));
    } else {
      body_file.emplace(FileStream{});
    }

    auto reader = std::make_unique<Reader>(
        std::move(head), std::move(*sigs_file), std::move(*body_file),
        std::optional<cache::Range>() // range
    );

    auto session = unwrap(ouinet::Session::create(
        std::move(reader), rq.method() == http::verb::head, yield));

    session.response_header().set(http_::response_source_hdr,
                                  http_::response_source_hdr_ouisync);

    return std::move(session);
  } catch (const sys::system_error &e) {
    LOG_WARN(yield, " Ouisync::serve exception: ", e.what());
    return std::unexpected(e.code());
  }
}

sys::error_code Ouisync::wait_for_impl(Async yield) {
  while (!_impl) {
    auto result = _impl_cv.wait(yield);
    if (!result) {
      return result.error();
    }
  }
  return {};
}

std::expected<std::vector<asio_utp::udp_multiplexer>, sys::error_code>
Ouisync::network_sockets(Async yield) {
  if (auto ec = wait_for_impl(yield)) {
    return std::unexpected(ec);
  }

  // Keep the impl alive in case `stop` is called while we're waiting.
  auto impl = _impl;

  // Only one coroutine opens the sockets, the others wait for it.
  while (impl->sockets_opening) {
    if (auto r = _sockets_cv.wait(yield); !r) {
      return std::unexpected(r.error());
    }
  }

  if (impl->sockets) {
    return *impl->sockets;
  }

  impl->sockets_opening = true;

  // Reset the flag and wake up the waiters even if this throws (e.g.,
  // `Async::Cancelled`), so that one of them can retry.
  struct Finish {
    Impl &impl;
    ConditionVariable &cv;
    ~Finish() {
      impl.sockets_opening = false;
      cv.notify();
    }
  } finish{*impl, _sockets_cv};

  auto ouisync_sockets = OuisyncSocket::open_all(*impl->session, yield);
  if (!ouisync_sockets) {
    return std::unexpected(ouisync_sockets.error());
  }

  std::vector<asio_utp::udp_multiplexer> sockets;
  sockets.reserve(ouisync_sockets->size());

  for (auto &ouisync_socket : *ouisync_sockets) {
    asio_utp::udp_multiplexer socket(yield.get_executor());
    socket.bind(std::make_unique<OuisyncSocket>(std::move(ouisync_socket)));
    sockets.push_back(std::move(socket));
  }

  impl->sockets = sockets;

  return sockets;
}

// Formats a bootstrap address as `HOST:PORT` as expected by
// `ouisync::Session::set_dht_routers`, using the default port if the address
// has none.
static std::string dht_router_str(const bittorrent::bootstrap::Address &addr) {
  namespace bs = bittorrent::bootstrap;

  struct Visitor {
    std::string operator()(const asio::ip::udp::endpoint &ep) const {
      return util::str(bs::Address(ep));
    }

    std::string operator()(const asio::ip::address &a) const {
      return util::str(
          bs::Address(asio::ip::udp::endpoint(a, bs::default_port)));
    }

    std::string operator()(const std::string &host) const {
      // Host names never contain a colon, so one means there's a port.
      if (host.find(':') != std::string::npos) {
        return host;
      }
      return util::str(host, ":", bs::default_port);
    }
  };

  return boost::apply_visitor(Visitor{}, addr);
}

std::expected<std::shared_ptr<bittorrent::DhtBase>, sys::error_code>
Ouisync::make_dht(const bittorrent::bootstrap::Config &bootstrap,
                  bool allow_local, Async yield) {
  auto sockets = network_sockets(yield);
  if (!sockets) {
    return std::unexpected(sockets.error());
  }

  if (sockets->empty()) {
    // No QUIC listener is bound.
    return std::unexpected(asio::error::no_protocol_option);
  }

  // `network_sockets` already waited for `_impl`, but `stop` might have been
  // called since.
  if (!_impl) {
    return std::unexpected(asio::error::not_connected);
  }

  // Keep the session alive in case `stop` is called while we're configuring.
  auto session = _impl->session;

  std::vector<std::string> routers;
  for (const auto &addr : bootstrap.collect()) {
    routers.push_back(dht_router_str(addr));
  }

  if (auto r = session->set_dht_routers(routers, yield); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = session->set_local_dht_enabled(allow_local, yield); !r) {
    return std::unexpected(r.error());
  }

  return std::make_shared<OuisyncDht>(yield.get_executor(), session,
                                      std::move(*sockets),
                                      yield.trace().tag("ouisync_dht"));
}

bool Ouisync::is_running() const { return _impl != nullptr; }

void Ouisync::stop() { auto impl = std::move(_impl); }

void init_log() { ouisync::init_log(); }

bool is_implemented() { return true; }

} // namespace ouinet::ouisync_service

namespace ouinet::util::file_io {
std::expected<size_t, sys::error_code> file_size(ouisync::FileStream &file) {
  return file.size();
}

std::expected<void, sys::error_code> fseek(ouisync::FileStream &file,
                                           size_t pos) {
  file.seek(pos);
  return {};
}
} // namespace ouinet::util::file_io
