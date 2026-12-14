#pragma once

#include "api.h"
#include "destination_keypair.h"
#include "namespaces.h"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/filesystem/path.hpp>

#include <expected>
#include <memory>
#include <variant>

namespace ouinet {

class Async;
class Cancel;
class I2pSession;
class I2pDestinationKeypair;
class Trace;

//
// Ensures I2P is running by (in this order):
//
// 1. Trying to connect to an existing I2P service running outside of Ouinet if
//    * `external_endpoint` is set in the config
// 2. If that fails, trying to spawn `i2pd` as child process if
//    * The OS supports child processes (iOS doesn't)
//    * Ouinet was compiled with `WITH_I2PD_EXE=ON`
//    * `i2p_exe_path` is set in the config
// 3. Trying to start `i2pd` in a separate thread, if
//    * Ouinet was compiled with `WITH_I2PD_LIB=ON`
//    * `use_i2p_lib` is `true` in the config
//
// While the service exists, it performs periodic health checks and attempts to
// restart the service if it fails.
//

class OUINET_I2P_API I2pService {
public:
  struct ConfigExternal {
    asio::ip::tcp::endpoint endpoint;
  };

  struct ConfigI2pdExe {
    fs::path i2pd_exe_path;
    fs::path datadir;
    uint16_t sam_port = 7656;
  };

  struct ConfigI2pdLib {
    fs::path datadir;
    uint16_t sam_port = 7656;
  };

  struct Config {
    std::optional<ConfigExternal> ext;
    std::optional<ConfigI2pdExe> i2pd_exe;
    std::optional<ConfigI2pdLib> i2pd_lib;
    // If set, the service loads the keypair from this file on startup and
    // stores a freshly generated one back when no stored one is found.
    std::optional<fs::path> identity_keypair_path;
    // Paths for the two health-check session keypairs (each a single-keypair
    // JSON file).  May be absent if persistence is not needed.
    std::optional<fs::path> health_check_session_a_path;
    std::optional<fs::path> health_check_session_b_path;
    // After this many consecutive failed i2p health-check rounds,
    // the service tears down and respawns the underlying i2pd.
    // 0 disables the restart completely
    size_t hc_fails_before_i2pd_restart = 0;
  };

  struct State {
    struct Starting {};
    struct Running {
      asio::ip::tcp::endpoint sam_endpoint;
      std::shared_ptr<I2pSession> session;
    };
    struct Aborted {};

    using Alternatives = std::variant<Starting, Running, Aborted>;

    template <class V>
      requires(!std::is_same_v<V, State> &&
               std::constructible_from<Alternatives, V>)
    State(V &&v) : value(std::forward<V>(v)) {}

    Alternatives value;

    template <class S> const S *as() const { return std::get_if<S>(&value); }

    template <class S> bool is() const { return as<S>() != nullptr; }
  };

  static I2pService start(Config, asio::any_io_executor, Cancel, Trace);

  State get_state() const;

  // Returns `State::Running` when the state is `Running` and `none` if no
  // more attempts to start the service will be made (the state is
  // `Aborted`). Note that even if state is `Running` it can later change if
  // the connection to the service is lost.
  std::optional<State::Running> await_running_state(Async) const;

  // Create a session with newly generated destination keypair (thus unique I2P
  // address).
  std::expected<I2pSession, sys::error_code> create_session(Async);

  // Create a session with existing destionation keypair.
  std::expected<I2pSession, sys::error_code>
      create_session(I2pDestinationKeypair, Async);

private:
  struct Inner;

  I2pService(std::shared_ptr<Inner> inner) : _inner(std::move(inner)) {}
  std::shared_ptr<Inner> _inner;
};

} // namespace ouinet
