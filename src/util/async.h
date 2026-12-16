#pragma once

#include "../task.h"
#include "../util/trace.h"
#include "cancel.h"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/associated_executor.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/spawn.hpp>

#include <expected>
#include <memory>
#include <type_traits>

namespace ouinet {

// This class is a successor of `asio::yield_context`. It contains
// `Trace` for debugging, and `Cancel` signal so we no longer need to
// pass both to every function. But more importantly, `Async` is "cancel
// aware", meaning that we no longer need to check whether the operation has
// been cancelled explicitly.
//
// `Async` also has optional (off by default) support for asio's per-operation
// cancellation: to enable it, create an `Async` with
// `Async::with_cancellation_slot`. Operations started with such `Async` as
// their completion token get a cancellation slot that emits
// `cancellation_type::total` when the `Cancel` fires. `total` because the
// result of a cancelled operation is discarded
// (`Async::Cancelled` is thrown instead), so the caller couldn't learn about
// any partial side effects. Operations that support only `terminal` or
// `partial` cancellation (e.g., `asio::async_read` or `asio::async_write`) are
// therefore not interrupted: they run to completion and then `Async::Cancelled`
// is thrown.
//
// Finally, `Async` does not support the `operator[]` for returning errors.
// Instead, the return type depends on the handler signature:
//
//   void()                  -> void
//   void(error_code)        -> std::expected<void, error_code>
//   void(error_code, T)     -> std::expected<T, error_code>
//   void(T), T not an error -> T
//
// The last one lets adapters be used for operations which produce a value
// even when they fail (e.g., the bytes read before `eof`):
//
//   auto [ec, n] = asio::async_read(s, buf, asio::as_tuple(yield));
//
//   sys::error_code ec;
//   auto n = asio::async_read(s, buf, asio::redirect_error(yield, ec));
class Async {
public:
  class Cancelled : public std::exception {
  public:
    Cancelled() {}

    virtual const char *what() const noexcept {
      return "Operation has been cancelled";
    }

    virtual ~Cancelled() noexcept {}
  };

  using executor_type = asio::any_io_executor;
  using cancellation_slot_type = asio::cancellation_slot;

  explicit Async(asio::yield_context asio_yield, Trace trace = {})
      : Async(std::move(asio_yield), Cancel{}, std::move(trace), false) {}

  explicit Async(asio::yield_context asio_yield, Cancel cancel,
                 Trace trace = {})
      : Async(std::move(asio_yield), std::move(cancel), std::move(trace),
              false) {}

  Async(Async &&) = default;
  Async &operator=(Async &&) = default;

  // Not defaulted because the copy gets its own (child) `Cancel` and
  // therefore must not share the cancellation slot state with `other`.
  Async(const Async &other)
      : _asio_yield(other._asio_yield), _trace(other._trace),
        _cancel(other._cancel),
        _cancellation_slot_enabled(other._cancellation_slot_enabled) {}

  Trace trace() const { return _trace; }

  Async with_trace(Trace trace) const {
    return Async(_asio_yield, _cancel, std::move(trace),
                 _cancellation_slot_enabled);
  }

  Async tag(std::string t) { return with_trace(_trace.tag(std::move(t))); }

  asio::any_io_executor get_executor() const {
    return _asio_yield.get_executor();
  }

  void spawn(Cancel cancel, auto lambda) {
    task::spawn_detached(
        _asio_yield.get_executor(),
        [lambda = std::move(lambda), cancel = std::move(cancel), trace = _trace,
         cancellation_slot_enabled =
             _cancellation_slot_enabled](asio::yield_context yield) mutable {
          lambda(Async(yield, std::move(cancel), std::move(trace),
                       cancellation_slot_enabled));
        },
        _trace);
  }

  void spawn(auto lambda) { spawn(_cancel, std::move(lambda)); }

  [[nodiscard]]
  Cancel::Connection cancel_slot(auto lambda) {
    return _cancel.connect(std::move(lambda));
  }

  void cancel() { _cancel(); }

  const Cancel &get_cancel() const { return _cancel; }

  // Enable asio-style per-operation cancellation on this `Async`.
  //
  // Returns a child of this `Async` with a bound cancellation slot connected to
  // the inner `Cancel`. Such `Async` can then be passed as the completion token
  // to any async operation that supports per-operation cancellation and when
  // the `Async` (or any of its ancestors) is cancelled, any cancellation
  // handler installed by the operation will be triggered.
  //
  // Note: The reason this method exists (as opposed to enabling the
  // cancellation slot by default) is that we want the per-operation
  // cancellation to be opt-in to not break legacy code. Eventually that legacy
  // code will be updated and this method can be removed.
  Async with_cancellation_slot() const {
    return Async(_asio_yield, _cancel, _trace, true);
  }

  // If cancellation slot is enabled (i.e., this `Async` was created with
  // `Async::with_cancellation_slot` or is a descendant of such `Async`),
  // returns a cancellation slot which emits `cancellation_type::total` when
  // this `Async` gets cancelled. Makes `asio::get_associated_cancellation_slot`
  // work on `Async`. Operations started with `Async` (with cancellation slot
  // enabled) as the completion token don't need it: they get a slot of their
  // own (see `async_result` below).
  //
  // If cancellation slot is disabled (which is the default), returns
  // an unconnected slot.
  //
  // NOTE: The slot doesn't fire if this `Async` was already cancelled before
  // this function was first called.
  cancellation_slot_type get_cancellation_slot() const {
    if (!_cancellation_slot_enabled) {
      return cancellation_slot_type{};
    }

    if (_cancellation_slot_state == nullptr) {
      _cancellation_slot_state = std::make_unique<CancellationSlotState>();
      _cancellation_slot_state->connection =
          const_cast<Cancel &>(_cancel).connect(
              [state = _cancellation_slot_state.get()] {
                state->signal.emit(asio::cancellation_type::total);
              });
    }

    return _cancellation_slot_state->signal.slot();
  }

  bool is_cancelled() const { return _cancel; }

  /// Returns a `Async` derived from `this` but which does not get cancelled
  /// when `this` gets cancelled.
  Async suppress_cancel() {
    // Don't forward `_cancellation_slot_enabled` to avoid unnecessary
    // allocation and connection of the cancellation signal (which is never
    // fired anyway).
    return Async(_asio_yield, _trace);
  }

  friend std::ostream &operator<<(std::ostream &os, const Async &y) {
    return os << y._trace;
  }

  // For running legacy API, try not to use it unless you feel confident in
  // re-implementing the cancellation throwing logic.
  asio::yield_context asio_yield() const { return _asio_yield; }

private:
  explicit Async(asio::yield_context asio_yield, Cancel cancel, Trace trace,
                 bool cancellation_slot_enabled)
      : _asio_yield(asio_yield), _trace(std::move(trace)),
        _cancel(std::move(cancel)),
        _cancellation_slot_enabled(cancellation_slot_enabled) {}

  struct CancellationSlotState {
    asio::cancellation_signal signal;
    Cancel::Connection connection;
  };

  template <typename, asio::completion_signature...>
  friend class ::boost::asio::async_result;

  asio::yield_context _asio_yield;
  Trace _trace;
  Cancel _cancel;

  bool _cancellation_slot_enabled = false;

  // Created lazily by `get_cancellation_slot`. Heap allocated so that its
  // address (captured by the `Cancel` connection) survives moves. Must be
  // declared after `_cancel` so it's destroyed (and disconnected) first.
  mutable std::unique_ptr<CancellationSlotState> _cancellation_slot_state;
};

static_assert(
    std::is_same_v<asio::associated_executor_t<Async>, asio::any_io_executor>);

namespace detail {

template <typename Function>
  requires std::invocable<Function, Async>
auto make_coroutine(Function &&func, Cancel cancel, Trace trace) {
  return [func = std::forward<Function>(func), cancel = std::move(cancel),
          trace = std::move(trace)](boost::asio::yield_context yield) mutable {
    func(Async(yield, std::move(cancel), std::move(trace)));
  };
}

} // namespace detail

/// Spawns a top-level coroutine
template <typename Function>
  requires std::invocable<Function, Async>
void spawn_detached(
    const boost::asio::any_io_executor &exec, Cancel cancel, Trace trace,
    Function &&func,
    std::source_location location = std::source_location::current()) {
  auto trace_ex = trace;
  task::spawn_detached(exec,
                       detail::make_coroutine(std::forward<Function>(func),
                                              std::move(cancel),
                                              std::move(trace)),
                       std::move(trace_ex), std::move(location));
}

/// Spawns a top-level coroutine
template <typename Function>
  requires std::invocable<Function, Async>
void spawn_detached(
    const boost::asio::any_io_executor &exec, Cancel cancel, Function &&func,
    std::source_location location = std::source_location::current()) {
  task::spawn_detached(exec,
                       detail::make_coroutine(std::forward<Function>(func),
                                              std::move(cancel), Trace()),
                       {}, std::move(location));
}

/// Spawns a top-level coroutine
template <typename Function>
  requires std::invocable<Function, Async>
void spawn_detached(
    const boost::asio::any_io_executor &exec, Trace trace, Function &&func,
    std::source_location location = std::source_location::current()) {
  auto trace_ex = trace;
  task::spawn_detached(exec,
                       detail::make_coroutine(std::forward<Function>(func),
                                              Cancel(), std::move(trace)),
                       std::move(trace_ex), std::move(location));
}

/// Spawns a top-level coroutine
template <typename Function>
  requires std::invocable<Function, Async>
void spawn_detached(
    const boost::asio::any_io_executor &exec, Function &&func,
    std::source_location location = std::source_location::current()) {
  task::spawn_detached(
      exec,
      detail::make_coroutine(std::forward<Function>(func), Cancel(), Trace()),
      std::move(location));
}

} // namespace ouinet

// This code allows `Async` to be passed to functions expecting a
// generic completion token.
//
// Inspired by Boost.Outcome code:
// https://www.boost.org/doc/libs/1_89_0/libs/outcome/doc/html/recipes/asio-integration-1-70.html
namespace boost::asio {
namespace detail {
template <class E>
concept IsEc = std::convertible_to<E, boost::system::error_code>;

template <typename Sig> struct ReturnType;
template <> struct ReturnType<void()> {
  using type = void;
};
template <IsEc E> struct ReturnType<void(E)> {
  using type = std::expected<void, boost::system::error_code>;
};
template <IsEc E, class T> struct ReturnType<void(E, T)> {
  using type = std::expected<T, boost::system::error_code>;
};
// A single non-error argument is returned as is. Lets adapters such as
// `asio::as_tuple(yield)` and `asio::redirect_error(yield, ec)` be used with
// `Async`, for operations that produce a value even when they fail.
template <class T>
  requires(!IsEc<T>)
struct ReturnType<void(T)> {
  using type = T;
};

// Note: in the non `void()` cases we still call the asio handler with
// first arg being `error_code` to instruct asio that it shouldn't
// throw on error.
template <typename Sig> struct ChangeSig;
template <> struct ChangeSig<void()> {
  using type = void();
};
template <IsEc E> struct ChangeSig<void(E)> {
  using type = void(boost::system::error_code,
                    std::expected<void, boost::system::error_code>);
};
template <IsEc E, typename T> struct ChangeSig<void(E, T)> {
  using type = void(boost::system::error_code,
                    std::expected<T, boost::system::error_code>);
};
template <typename T>
  requires(!IsEc<T>)
struct ChangeSig<void(T)> {
  using type = void(T);
};

template <typename Handler, typename Sig> struct Wrap;

template <typename Handler> struct Wrap<Handler, void()> {
  using executor_type = asio::associated_executor_t<Handler>;
  using cancellation_slot_type = asio::cancellation_slot;

  Handler handler;
  // Slot of the per-operation signal created in
  // `async_result<ouinet::Async>::async_initiate_impl`.
  asio::cancellation_slot slot;

  void operator()() { handler(); }

  executor_type get_executor() const { return handler.get_executor(); }

  cancellation_slot_type get_cancellation_slot() const noexcept { return slot; }
};

template <typename Handler, IsEc E> struct Wrap<Handler, void(E)> {
  using executor_type = asio::associated_executor_t<Handler>;
  using cancellation_slot_type = asio::cancellation_slot;

  Handler handler;
  // Slot of the per-operation signal created in
  // `async_result<ouinet::Async>::async_initiate_impl`.
  asio::cancellation_slot slot;

  void operator()(boost::system::error_code ec) {
    if (!ec) {
      handler(boost::system::error_code{},
              std::expected<void, boost::system::error_code>());
    } else {
      handler(boost::system::error_code{}, std::unexpected(ec));
    }
  }

  executor_type get_executor() const { return handler.get_executor(); }

  cancellation_slot_type get_cancellation_slot() const noexcept { return slot; }
};

template <typename Handler, IsEc E, typename T>
struct Wrap<Handler, void(E, T)> {
  using executor_type = asio::associated_executor_t<Handler>;
  using cancellation_slot_type = asio::cancellation_slot;

  Handler handler;
  // Slot of the per-operation signal created in
  // `async_result<ouinet::Async>::async_initiate_impl`.
  asio::cancellation_slot slot;

  void operator()(boost::system::error_code ec, T arg) {
    if (!ec) {
      handler(boost::system::error_code{},
              std::expected<T, boost::system::error_code>(std::move(arg)));
    } else {
      handler(boost::system::error_code{}, std::unexpected(ec));
    }
  }

  executor_type get_executor() const { return handler.get_executor(); }

  cancellation_slot_type get_cancellation_slot() const noexcept { return slot; }
};

template <typename Handler, typename T>
  requires(!IsEc<T>)
struct Wrap<Handler, void(T)> {
  using executor_type = asio::associated_executor_t<Handler>;
  using cancellation_slot_type = asio::cancellation_slot;

  Handler handler;
  // Slot of the per-operation signal created in
  // `async_result<ouinet::Async>::async_initiate_impl`.
  asio::cancellation_slot slot;

  void operator()(T arg) { handler(std::move(arg)); }

  executor_type get_executor() const { return handler.get_executor(); }

  cancellation_slot_type get_cancellation_slot() const noexcept { return slot; }
};
} // namespace detail

template <typename Signature> class async_result<ouinet::Async, Signature> {
public:
  using return_type = typename detail::ReturnType<Signature>::type;

  template <typename Initiation, typename... Args>
    requires(!std::same_as<return_type, void>)
  static return_type initiate(Initiation &&initiation,
                              const ouinet::Async &token, Args &&...args) {
    return_type ret = async_initiate_impl(std::forward<Initiation>(initiation),
                                          token, std::forward<Args>(args)...);

    if (token._cancel)
      throw ouinet::Async::Cancelled();
    return ret;
  }

  // Specialization of the above to `void` return types.
  template <typename Initiation, typename... Args>
    requires(std::same_as<return_type, void>)
  static void initiate(Initiation &&initiation, const ouinet::Async &token,
                       Args &&...args) {
    async_initiate_impl(std::forward<Initiation>(initiation), token,
                        std::forward<Args>(args)...);

    if (token._cancel)
      throw ouinet::Async::Cancelled();
  }

private:
  template <typename Initiation, typename... Args>
  static auto async_initiate_impl(Initiation &&initiation,
                                  const ouinet::Async &token, Args &&...args) {
    auto asio_yield = token._asio_yield;

    using OurSig = typename detail::ChangeSig<Signature>::type;

    cancellation_slot slot;
    cancellation_signal signal;
    ouinet::Cancel::Connection connection;

    // Per-operation cancellation (if enabled, see
    // `Async::with_cancellation_slot`) emit on `signal` when the `Cancel`
    // fires.
    //
    // A `Cancel` that has already fired doesn't fire new connections, so an
    // operation started with an already cancelled `Async` is not interrupted
    // (it runs to completion and then `Async::Cancelled` is thrown). Starting
    // operations with a cancelled `Async` is considered a bug anyway.
    //
    // These live on the coroutine stack, which is fine because with
    // `yield_context` this function returns only after the operation
    // completes. `connection` is declared after `signal` so it's destroyed
    // (and disconnected) first.
    if (token._cancellation_slot_enabled) {
      connection = const_cast<ouinet::Cancel &>(token._cancel).connect([&] {
        signal.emit(cancellation_type::total);
      });
      slot = signal.slot();
    }

    return async_initiate<yield_context, OurSig>(
        [&, init = std::forward<Initiation>(initiation)](
            auto &&handler, auto &&...call_args) mutable {
          std::move(init)(
              detail::Wrap<std::decay_t<decltype(handler)>, Signature>{
                  std::forward<decltype(handler)>(handler), slot},
              std::forward<decltype(call_args)>(call_args)...);

          // NOTE: Don't touch anything captured by reference past this
          // point: `yield_context` runs this outside of the coroutine, and
          // if the operation completes inline the coroutine may resume and
          // finish (freeing its stack) before `init` returns.
        },
        asio_yield, std::forward<Args>(args)...);
  }
};
} // namespace boost::asio
