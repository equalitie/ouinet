#include "service.h"
#include "address.h"
#include "async_sleep.h"
#include "destination_keypair.h"
#include "i2pd.h"
#include "logger.h"
#include "session.h"
#include "util/async.h"
#include "util/overloaded.h"
#include "util/select.h"
#include "util/spawn_for_result.h"
#include "util/str.h"
#include "util/trace.h"
#include "util/watch.h"

#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/filesystem/operations.hpp>
#include <sstream>

namespace ouinet {

using State = I2pService::State;
using namespace std::chrono_literals;
using tcp = asio::ip::tcp;

struct Connection {
  I2pSession session;
  tcp::socket socket;
};

struct Init {
  struct External {
    tcp::endpoint sam_endpoint;
    std::shared_ptr<I2pSession> session;
  };

  struct Internal {
    I2pd i2pd;
    std::shared_ptr<I2pSession> session;
  };

  std::shared_ptr<I2pSession> &session() {
    return std::visit(
        overloaded{[](External &v) -> auto & { return v.session; },
                   [](Internal &v) -> auto & { return v.session; }},
        value);
  }

  tcp::endpoint sam_endpoint() const {
    return std::visit(
        overloaded{[](External const &v) { return v.sam_endpoint; },
                   [](Internal const &v) { return v.i2pd.sam_endpoint(); }},
        value);
  }

  using Alternatives = std::variant<External, Internal>;

  template <class V>
    requires(!std::is_same_v<V, Init> &&
             std::constructible_from<Alternatives, V>)
  Init(V &&v) : value(std::forward<V>(v)) {}

  Alternatives value;
};

struct I2pService::Inner {
  Config config;
  LifetimeCancel cancel;
  TaskHandle<void> task;
  Watch<State>::Producer state;

  Inner(Config config, asio::any_io_executor exec)
      : config(std::move(config)), state(exec, State::Starting{}) {}

  Watch<State> get_state_watch() const { return Watch<State>(state); }

  static std::optional<I2pDestinationKeypair>
  load_keypair(const fs::path &path) {
    if (!fs::exists(path)) {
      LOG_DEBUG("No stored I2P keypair at: ", path);
      return {};
    }
    fs::ifstream ifs(path);
    std::stringstream buf;
    buf << ifs.rdbuf();
    auto kp = I2pDestinationKeypair::from_json_string(buf.str());
    if (kp)
      LOG_DEBUG("Loaded I2P keypair from: ", path);
    else
      LOG_WARN("Failed to parse I2P keypair from: ", path);
    return kp;
  }

  static void store_keypair(const fs::path &path,
                            const I2pDestinationKeypair &kp) {
    LOG_DEBUG("Storing I2P keypair to: ", path);
    fs::ofstream ofs(path);
    ofs << kp.to_json_string();
  }

  // Creates a session, reusing the keypair stored at `keypair_path` when
  // there is one and generating a fresh one (written back to that path)
  // otherwise. Retries until `max_duration` is exhausted.
  std::expected<I2pSession, sys::error_code> create_i2p_session_with_retry(
      tcp::endpoint sam_endpoint, const std::optional<fs::path> &keypair_path,
      std::chrono::steady_clock::duration max_duration, Async yield,
      uint8_t hop_count = 3) {
    using R = std::expected<I2pSession, sys::error_code>;

    std::optional<I2pDestinationKeypair> stored;
    if (keypair_path)
      stored = load_keypair(*keypair_path);

    if (stored)
      LOG_DEBUG(yield, " Trying to reuse stored session");

    auto now = std::chrono::steady_clock::now;

    sys::error_code last_error = asio::error::fault;

    auto start = now();
    auto end = start + max_duration;

    while (true) {
      auto iter_start = now();

      if (end <= iter_start) {
        break;
      }

      auto session = timeout(
          end - iter_start,
          [&](Async yield) -> R {
            if (!stored)
              return I2pSession::create(sam_endpoint, yield, hop_count);
            auto sam = Sam::connect(sam_endpoint, yield);
            if (!sam)
              return std::unexpected(sam.error());
            // Copy rather than move: a later retry needs `stored` intact.
            return I2pSession::create(std::move(*sam), *stored, yield,
                                      hop_count);
          },
          yield);

      if (session) {
        if (stored) {
          LOG_DEBUG(yield, " Reused stored session");
        } else if (keypair_path) {
          store_keypair(*keypair_path, session->destination_keypair());
        }
        return session;
      }

      last_error = session.error();

      auto actual_duration = now() - iter_start;

      if (actual_duration < 1s) {
        async_sleep(1s - actual_duration, yield);
      }
    }

    if (stored)
      LOG_WARN(yield, " Stored session failed: ", last_error.message());

    return std::unexpected(last_error);
  }

  std::expected<std::pair<Connection, Connection>, sys::error_code>
  connected_pair(I2pSession client_session, I2pSession server_session,
                 Async yield) {
    using R = std::expected<tcp::socket, sys::error_code>;

    auto addr = server_session.local_addr();

    WaitCondition wc(yield.get_executor());

    auto server_task = spawn_for_result(
        yield.get_executor(), yield.get_cancel(), yield.trace(),
        [&](Async yield) {
          return timeout(
              60s,
              [&](Async yield) -> R { return server_session.accept(yield); },
              yield);
        });

    auto client_socket = timeout(
        60s,
        [&](Async yield) -> R { return client_session.connect(addr, yield); },
        yield);

    if (!client_socket) {
      server_task.cancel();
    }

    auto server_socket = std::move(server_task.wait_ref(yield));

    if (!client_socket)
      return std::unexpected(client_socket.error());
    if (!server_socket)
      return std::unexpected(server_socket.error());

    return std::pair(
        Connection{std::move(client_session), std::move(*client_socket)},
        Connection{std::move(server_session), std::move(*server_socket)});
  }

  bool ping(tcp::socket &s0, tcp::socket &s1, uint64_t n, Async yield) {
    auto wr = asio::async_write(s0, asio::buffer((void *)&n, sizeof(n)), yield);
    if (!wr)
      return false;
    decltype(n) n_received;
    auto rr = asio::async_read(
        s1, asio::buffer((void *)&n_received, sizeof(n_received)), yield);
    if (!rr)
      return false;
    return n == n_received;
  }

  // Returns true if the health check passed, false on any type of failure
  bool keep_performing_health_check(const Init &init, Async yield) {
    LOG_DEBUG(yield, " Creating health check session 1/2");

    auto session0 = create_i2p_session_with_retry(
        init.sam_endpoint(), config.health_check_session_a_path, 2min, yield,
        0);

    if (!session0) {
      LOG_DEBUG(yield,
                " Health check session 1 creation failed: ", session0.error());
      return false;
    }

    LOG_DEBUG(yield, " Health check session 1/2 established, local_addr: ",
              session0->local_addr().to_b32());

    LOG_DEBUG(yield, " Creating health check session 2/2");

    auto session1 = create_i2p_session_with_retry(
        init.sam_endpoint(), config.health_check_session_b_path, 2min, yield,
        0);

    if (!session1) {
      LOG_DEBUG(yield, " Session 2 creation failed: ", session1.error());
      return false;
    }

    LOG_DEBUG(yield, " Health check session 2/2 established, local_addr: ",
              session1->local_addr().to_b32());

    LOG_DEBUG(yield, " Performing self connection check");

    auto connections =
        connected_pair(std::move(*session0), std::move(*session1), yield);

    if (!connections) {
      LOG_DEBUG(yield, " Health check failed in self connection: ",
                connections.error());
      return false;
    }

    LOG_DEBUG(yield,
              " Self connection passed. SAM endpoint: ", init.sam_endpoint());

    uint64_t n = 0;
    while (
        ping(connections->first.socket, connections->second.socket, n, yield)) {
      ++n;
      async_sleep(10s, yield);
    }

    LOG_DEBUG(yield, " Health check failed in ping");
    return true;
  }

  std::optional<Init> try_external_service(Async yield) {
    auto conf = config.ext;

    if (!conf) {
      LOG_DEBUG(yield, " Not configured");
      return {};
    }

    LOG_DEBUG(yield, " Creating main session");

    auto session = create_i2p_session_with_retry(
        conf->endpoint, config.identity_keypair_path, 10s, yield);

    if (!session) {
      LOG_DEBUG(yield, " Main session creation failed: ", session.error());
      return {};
    }

    auto sptr = std::make_shared<I2pSession>(std::move(*session));
    state.send(State::Running{conf->endpoint, sptr});
    return Init::External{conf->endpoint, sptr};
  }

  std::optional<Init> try_i2pd_exe(Async yield) {
    auto &conf = config.i2pd_exe;

    if (!conf) {
      LOG_DEBUG(yield, " Not configured");
      return {};
    }

    if (!I2pd::is_start_exe_implemented()) {
      LOG_DEBUG(yield, " Not compiled with WITH_I2PD_EXE=ON");
      return {};
    }

    LOG_DEBUG(yield, " Starting ", conf->i2pd_exe_path);
    auto i2pd =
        I2pd::start_exe(conf->i2pd_exe_path,
                        I2pd::Config(conf->datadir, conf->sam_port), yield);

    if (!i2pd) {
      LOG_DEBUG(yield, " Failed to start i2pd: ", i2pd.error());
      return {};
    }

    LOG_DEBUG(yield, " Creating main session");

    auto session = create_i2p_session_with_retry(
        i2pd->sam_endpoint(), config.identity_keypair_path, 2min, yield);

    if (!session) {
      LOG_DEBUG(yield, " Main session creation failed: ", session.error());
      return {};
    }

    auto ep = i2pd->sam_endpoint();
    auto sptr = std::make_shared<I2pSession>(std::move(*session));
    state.send(State::Running{ep, sptr});
    return Init::Internal{std::move(*i2pd), sptr};
  }

  std::optional<Init> try_i2pd_lib(Async yield) {
    auto &conf = config.i2pd_lib;

    if (!conf) {
      LOG_DEBUG(yield, " Not configured");
      return {};
    }

    if (!I2pd::is_start_lib_implemented()) {
      LOG_DEBUG(yield, " Not compiled with WITH_I2PD_LIB=ON");
      return {};
    }

    LOG_DEBUG(yield, " Starting");
    auto i2pd = I2pd::start_lib(I2pd::Config(conf->datadir, conf->sam_port),
                                yield.trace());

    if (!i2pd) {
      LOG_DEBUG(yield, " Failed to start i2pd: ", i2pd.error());
      return {};
    }

    LOG_DEBUG(yield, " Creating main session");

    auto session = create_i2p_session_with_retry(
        i2pd->sam_endpoint(), config.identity_keypair_path, 2min, yield);

    if (!session) {
      LOG_DEBUG(yield, " Main session creation failed: ", session.error());
      return {};
    }

    auto ep = i2pd->sam_endpoint();
    auto sptr = std::make_shared<I2pSession>(std::move(*session));
    state.send(State::Running{ep, sptr});
    return Init::Internal{std::move(*i2pd), sptr};
  }

  void run(Async yield) {
    auto slot = cancel.connect([&] { yield.cancel(); });

    auto delay = 3s;

    while (true) {
      size_t option_count =
          (config.ext ? 1 : 0) +
          (config.i2pd_exe && I2pd::is_start_exe_implemented() ? 1 : 0) +
          (config.i2pd_lib && I2pd::is_start_lib_implemented() ? 1 : 0);

      if (option_count == 0) {
        LOG_WARN(yield, " No I2P service to try, aborting");
        state.send(State::Aborted{});
        return;
      }

      std::optional<Init> init;
      if (auto i = try_external_service(yield.tag("ext")))
        init = std::move(i);
      else if (auto i = try_i2pd_exe(yield.tag("exe")))
        init = std::move(i);
      else if (auto i = try_i2pd_lib(yield.tag("lib")))
        init = std::move(i);

      if (!init) {
        async_sleep(delay, yield);
        continue;
      }

      // Count consecutive failed HC rounds; once we hit the configured limit,
      // we respawn i2pd.
      size_t consecutive_hc_fails = 0;

      while (true) {
        bool reached_self_connect = keep_performing_health_check(*init, yield);
        if (reached_self_connect) {
          consecutive_hc_fails = 0;
        } else {
          ++consecutive_hc_fails;
          LOG_WARN(yield, " Health check failed (", consecutive_hc_fails, "/",
                   config.hc_fails_before_i2pd_restart,
                   " consecutive)");
          // keep_performing_health_check only delays on success so we pause
          // in case the failure was immediate
          async_sleep(delay, yield);
        }
        if (config.hc_fails_before_i2pd_restart > 0 &&
            consecutive_hc_fails >= config.hc_fails_before_i2pd_restart) {
          LOG_WARN(yield, " Restarting i2pd after ", consecutive_hc_fails,
                   " consecutive health check failures");
          break;
        }
      }

      async_sleep(delay, yield);
    }
  }
};

/* static */
I2pService I2pService::start(Config config, asio::any_io_executor exec,
                             Cancel cancel, Trace trace) {
  auto inner = std::make_shared<Inner>(std::move(config), exec);

  inner->task =
      spawn_for_result(exec, cancel, trace, [inner = inner.get()](Async yield) {
        if (yield.is_cancelled())
          return;
        inner->run(yield.tag("I2pService"));
      });

  return I2pService(std::move(inner));
}

std::optional<State::Running>
I2pService::await_running_state(Async yield) const {
  Watch<State> watch(_inner->state);

  while (watch.await_change(yield)) {
    if (auto running_state = _inner->state.value().as<State::Running>()) {
      return *running_state;
    }
  }

  return {};
}

State I2pService::get_state() const { return _inner->state.value(); }

std::expected<I2pSession, sys::error_code>
I2pService::create_session(Async yield) {
  auto running_state = await_running_state(yield);

  if (!running_state) {
    return std::unexpected(asio::error::service_not_found);
  }

  return I2pSession::create(running_state->sam_endpoint, yield);
}

std::expected<I2pSession, sys::error_code>
I2pService::create_session(I2pDestinationKeypair keypair, Async yield) {
  auto running_state = await_running_state(yield);

  if (!running_state) {
    return std::unexpected(asio::error::service_not_found);
  }

  auto sam = Sam::connect(running_state->sam_endpoint, yield);
  if (!sam)
    return std::unexpected(sam.error());

  return I2pSession::create(std::move(*sam), std::move(keypair), yield);
}

} // namespace ouinet
