#pragma once

#include <iostream>

#include "async_sleep.h"
#include "util/async.h"
#include "util/cancel.h"
#include "util/executor.h"

namespace ouinet {

struct Progress {
  Progress(const util::AsioExecutor &ex, std::string message)
      : _message(std::move(message)) {
    // `async_sleep` throws `Async::Cancelled` once `_cancel` fires.
    spawn_detached(ex, _cancel, [&](Async yield) {
      const char p[] = {'|', '/', '-', '\\'};

      while (true) {
        std::cerr << _message << "... " << p[_i++ % 4] << '\r';
        async_sleep(std::chrono::milliseconds(200), yield);
      }
    });
  }

  ~Progress() {
    std::cerr << _message << " done. Took " << ((float)_i / 5)
              << " seconds\r\n";
    _cancel();
  }

private:
  Cancel _cancel;
  std::string _message;
  unsigned _i = 0;
};

} // namespace ouinet
