#pragma once

#include <chrono>
#include <string>
#include <string_view>

#include "api.h"
#include "util/async.h"
#include "util/hash.h"

#include <boost/asio/ssl/context.hpp>

namespace ouinet::ssl::ca_updater {

using namespace std::string_view_literals;
using namespace std::chrono_literals;

class OUINET_COMMON_API CACertUpdater {
protected:
  virtual bool was_stopped() = 0;

  virtual std::expected<std::string, sys::error_code>
  download(std::string_view url, std::size_t max_file_size,
           unsigned max_redirects) = 0;

  virtual void on_update(asio::ssl::context &&new_ctx,
                         std::string_view cacert_filename) = 0;

public:
  constexpr static auto DOWNLOAD_SOURCE = "https://curl.se/ca/cacert.pem"sv;
  constexpr static auto CHECKSUM_DOWNLOAD_SOURCE =
      "https://curl.se/ca/cacert.pem.sha256"sv;

  constexpr static auto CACERT_FILENAME = "cacert.pem"sv;
  constexpr static auto CACERT_TMP_FILENAME = "cacert.pem.tmp"sv;
  constexpr static auto CHECKSUM_FILENAME = "cacert.pem.sha256"sv;

  constexpr static auto CACERT_FILE_SIZE_LIMIT = 4 * 1024 * 1024;
  constexpr static auto CHECKSUM_FILE_SIZE_LIMIT = 128;

  constexpr static auto RETRY_AFTER = 6h;
  constexpr static auto RETRY_AFTER_INITIAL_ERROR = 5s;
  constexpr static auto RETRY_AFTER_ERROR_MAX_SLEEP = 1h;

private:
  fs::path _parent_dir;
  fs::path _cacert_file;
  fs::path _tmp_file;

  Async &_yield;

public:
  virtual ~CACertUpdater() = default;
  CACertUpdater(std::string_view ca_cert_store_path, Async &yield);
  void update_loop();
};

} // namespace ouinet::ssl::ca_updater
