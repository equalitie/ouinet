#pragma once

#include "async.h"
#include "cancel.h"
#include "condition_variable.h"
#include <boost/intrusive/list.hpp>

namespace ouinet {

/*
 * Implement a simple queue-like scheduler. It allows coroutines to be
 * scheduled in a FIFO queue and run `max_running_jobs` of them concurrently.
 *
 * Usage:
 *
 * const size_t max_running_jobs = 5;
 *
 * Scheduler s(exec, max_running_jobs);
 *
 * for (size_t i = 0; i < 100; ++i) {
 *     spawn(exec, [&s] (Async yield) {
 *         // This blocks if we have more than `max_running_jobs` number of
 *         // Slots instantiated already. When a `slot` is destroyed (by
 *         // running out of scope) from some other coroutine, the next
 *         // coroutine in queue blocking on `wait_for_slot` will resume.
 *
 *         auto slot = s.wait_for_slot(yield);
 *         if (!slot) return;
 *
 *         // Do your async tasks here with the guarantee that there will be
 *         // at most max_running_jobs running of them at any given time.
 *
 *         // ...
 *     });
 * }
 */

class Scheduler {
private:
  using ListHook = boost::intrusive::list_base_hook<>;

  template <class T> using List = boost::intrusive::list<T>;

  struct Waiter : public ListHook {
    Waiter(const AsioExecutor &exec) : cv(exec) {}
    ConditionVariable cv;
  };

public:
  class Slot : public ListHook {
  private:
    using OnExit = std::function<void()>;

  public:
    Slot() : scheduler(nullptr) {}

    Slot(const Slot &) = delete;

    Slot(Slot &&o) : scheduler(o.scheduler) {
      swap_nodes(o);
      o.scheduler = nullptr;
    }

    Slot &operator=(Slot &&o) {
      if (scheduler)
        scheduler->release_slot(*this);

      swap_nodes(o);
      scheduler = o.scheduler;
      o.scheduler = nullptr;
      return *this;
    }

    ~Slot();

  private:
    friend class Scheduler;
    Slot(Scheduler *s) : scheduler(s) {}

  private:
    Scheduler *scheduler = nullptr;
  };

public:
  Scheduler(const AsioExecutor &, size_t max_running_jobs = 1);
  Scheduler(asio::io_context &, size_t max_running_jobs = 1);

  // Fails with `operation_aborted` if the scheduler is destroyed while
  // waiting, and throws `Async::Cancelled` if `yield` gets cancelled.
  [[nodiscard]]
  std::expected<Slot, sys::error_code> wait_for_slot(Async yield);

  Slot get_slot() {
    Slot slot(this);
    _slots.push_back(slot);
    return slot;
  }

  size_t max_running_jobs() const { return _max_running_jobs; }

  size_t slot_count() const { return _slots.size(); }
  size_t waiter_count() const { return _waiters.size(); }

  ~Scheduler();

private:
  void release_slot(Slot &);

private:
  AsioExecutor _exec;
  size_t _max_running_jobs;
  List<Slot> _slots;
  List<Waiter> _waiters;
};

inline Scheduler::Scheduler(const AsioExecutor &exec, size_t max_running_jobs)
    : _exec(exec), _max_running_jobs(max_running_jobs) {}

inline Scheduler::Scheduler(asio::io_context &ctx, size_t max_running_jobs)
    : _exec(ctx.get_executor()), _max_running_jobs(max_running_jobs) {}

inline std::expected<Scheduler::Slot, sys::error_code>
Scheduler::wait_for_slot(Async yield) {
  while (_slots.size() >= _max_running_jobs) {
    if (yield.is_cancelled())
      throw Async::Cancelled();

    Waiter waiter(_exec);

    _waiters.push_back(waiter);

    // Cancelling `yield` wakes us up, but must not throw before `waiter`
    // is unlinked.
    auto result = waiter.cv.wait(yield.get_cancel(), yield.suppress_cancel());

    if (!waiter.is_linked()) {
      // `this` scheduler has been destroyed
      if (yield.is_cancelled())
        throw Async::Cancelled();
      return std::unexpected(asio::error::operation_aborted);
    }

    _waiters.erase(_waiters.iterator_to(waiter));

    if (yield.is_cancelled())
      throw Async::Cancelled();
    if (!result)
      return std::unexpected(result.error());
  }

  Slot slot(this);
  _slots.push_back(slot);
  return slot;
}

inline Scheduler::Slot::~Slot() {
  if (scheduler)
    scheduler->release_slot(*this);
}

inline void Scheduler::release_slot(Slot &slot) {
  _slots.erase(_slots.iterator_to(slot));
  if (_waiters.empty())
    return;
  Waiter &next = _waiters.front();
  next.cv.notify();
}

inline Scheduler::~Scheduler() {
  for (auto &slot : _slots) {
    slot.scheduler = nullptr;
  }

  for (auto &waiter : _waiters) {
    waiter.cv.notify(asio::error::operation_aborted);
  }
}

} // namespace ouinet
