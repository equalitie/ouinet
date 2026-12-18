#include "ca_updater.h"
#include "async_sleep.h"
#include "logger.h"
#include "namespaces.h"
#include <boost/filesystem.hpp>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace ouinet::ssl::ca_updater {

using namespace std::chrono_literals;
using namespace std::string_view_literals;

namespace { // anonymous namespace

struct CACERT_Timestamp {
  std::string timezone;
  std::time_t timestamp;
};

std::optional<CACERT_Timestamp>
parse_cacert_timestamp(const std::string_view cacert_data, Async &yield) {
  constexpr auto prefix = "## Certificate data from Mozilla as of:"sv;

  const auto prefix_pos = cacert_data.find(prefix);
  if (prefix_pos == std::string::npos)
    return {};
  const auto timestamp_begin = prefix_pos + prefix.length();
  const auto timestamp_end = cacert_data.find_first_of("\r\n", timestamp_begin);
  if (timestamp_end == std::string::npos)
    return {};

  auto timestamp_str =
      cacert_data.substr(timestamp_begin, timestamp_end - timestamp_begin);
  while (timestamp_str.starts_with(' '))
    timestamp_str.remove_prefix(1);
  while (timestamp_str.ends_with(' '))
    timestamp_str.remove_suffix(1);
  if (timestamp_str.empty())
    return {};

  std::istringstream input{std::string{timestamp_str}};
  input.imbue(std::locale::classic());

  std::tm tm{};
  // Certificate data from Mozilla as of: Thu Dec  3 04:12:02 2026 GMT
  if (!(input >> std::get_time(&tm, "%a %b %d %T %Y"))) {
    LOG_ERROR(yield,
              " Failed to parse cacert timestamp. Input: ", timestamp_str);
    return {};
  }
  const auto timestamp = std::mktime(&tm);
  if (timestamp == std::time_t{-1}) {
    LOG_ERROR(yield,
              " Failed to convert cacert timestamp. Input: ", timestamp_str);
    return {};
  }

  CACERT_Timestamp result{
      .timezone = "",
      .timestamp = timestamp,
  };
  if (!(input >> result.timezone)) {
    LOG_WARN(yield, " Failed to parse cacert timestamp timezone. Input: ",
             timestamp_str);
    result.timezone = "";
  }
  return result;
}

// format: checksum, 2 spaces, filename, \n newline
std::optional<util::SHA256::digest_type>
parse_sha256_checksum_file(std::string_view checksum_file_data,
                           const std::string_view requested_filename,
                           Async &yield) {
  while (!checksum_file_data.empty() &&
         std::isspace((unsigned char)checksum_file_data.front())) {
    checksum_file_data.remove_prefix(1);
  }
  while (!checksum_file_data.empty()) {
    // Get line
    const auto newline_pos = checksum_file_data.find_first_of("\n\r"sv);
    const std::string_view line =
        newline_pos == std::string_view::npos
            ? checksum_file_data
            : checksum_file_data.substr(0, newline_pos);
    checksum_file_data.remove_prefix(line.length());
    while (!checksum_file_data.empty() &&
           std::isspace((unsigned char)checksum_file_data.front())) {
      checksum_file_data.remove_prefix(1);
    }
    // Get hash and filename
    const auto separator_pos = line.find("  "sv);
    const bool separator_found =
        separator_pos != std::string_view::npos && separator_pos != 0;
    const bool only_one_separator_found =
        line.find(' ', separator_pos + 2) == std::string_view::npos;
    if (!separator_found || !only_one_separator_found) {
      LOG_WARN(yield, " Skipping malformed line from hash check:", line);
      continue;
    }
    const std::string_view found_filename = line.substr(separator_pos + 2);
    if (found_filename == requested_filename) {
      return util::from_hex<util::SHA256::digest_type>(
          line.substr(0, separator_pos));
    }
  }
  return {};
}

} // anonymous namespace

CACertUpdater::CACertUpdater(const std::string_view ca_cert_store_path,
                             Async &yield)
    : _yield(yield) {
  if (const fs::path cacert_store{ca_cert_store_path};
      fs::is_regular_file(cacert_store)) {
    _parent_dir = cacert_store.parent_path();
    _cacert_file = cacert_store;
    _tmp_file = cacert_store.parent_path() / CACERT_TMP_FILENAME;
  } else {
    _parent_dir = cacert_store;
    _cacert_file = cacert_store / CACERT_FILENAME;
    _tmp_file = cacert_store / CACERT_TMP_FILENAME;
  }
  if (!fs::is_directory(_parent_dir))
    throw std::logic_error{"CA certificate store directory does not exist. "
                           "Refusing to write. "};
}

void CACertUpdater::update_loop() {
  bool success = false;
  bool first_run = true;
  auto current_timeout_after_error = RETRY_AFTER_INITIAL_ERROR;

  util::SHA256::digest_type hash_of_currently_loaded_cacert;
  std::optional<CACERT_Timestamp> timestamp_of_currently_loaded_cacert;

  {
    const auto currently_loaded_cacert =
        util::file_io::read_whole_file(_yield, _cacert_file);
    if (currently_loaded_cacert) {
      timestamp_of_currently_loaded_cacert =
          parse_cacert_timestamp(currently_loaded_cacert.value(), _yield);
      hash_of_currently_loaded_cacert =
          util::sha256_digest(currently_loaded_cacert.value());
    } else
      LOG_WARN(_yield, " Failed to read cacert file: ",
               currently_loaded_cacert.error());
  }
  while (!was_stopped()) {
    if (!first_run) {
      // async_sleep here instead of deep inside while
      // while(!was_stopped()) {} because here we did not store a lot of
      // things in memory.
      if (success) {
        success = false;
        current_timeout_after_error = RETRY_AFTER_INITIAL_ERROR;
        async_sleep(RETRY_AFTER, _yield);
      } else {
        async_sleep(current_timeout_after_error, _yield);
        current_timeout_after_error *= 2;
        if (current_timeout_after_error > RETRY_AFTER_ERROR_MAX_SLEEP)
          current_timeout_after_error = RETRY_AFTER_ERROR_MAX_SLEEP;
      }
      if (was_stopped()) {
        break;
      }
    }
    first_run = false;

    const auto downloaded_checksum_file =
        download(CHECKSUM_DOWNLOAD_SOURCE, CHECKSUM_FILE_SIZE_LIMIT, 8);
    if (!downloaded_checksum_file) {
      continue;
    }

    const auto downloaded_checksum = parse_sha256_checksum_file(
        downloaded_checksum_file.value(), CACERT_FILENAME, _yield);
    if (!downloaded_checksum.has_value())
      continue;

    if (downloaded_checksum.value() == hash_of_currently_loaded_cacert) {
      success = true;
      continue;
    }

    const auto downloaded_cert_data =
        download(DOWNLOAD_SOURCE, CACERT_FILE_SIZE_LIMIT, 8);
    if (!downloaded_cert_data)
      continue;

    const auto calculated_checksum =
        util::sha256_digest(downloaded_cert_data.value());
    if (downloaded_checksum.value() != calculated_checksum) {
      LOG_WARN(_yield, " Downloaded file checksum mismatch.");
      continue;
    }

    const auto downloaded_cacert_timestamp =
        parse_cacert_timestamp(downloaded_cert_data.value(), _yield);
    bool accept_new_timestamp = false;
    if (!timestamp_of_currently_loaded_cacert.has_value() ||
        !downloaded_cacert_timestamp.has_value()) {
      LOG_WARN(_yield, " Accepting potentially outdated cacert. "
                       "Timestamps unavailable.");
      accept_new_timestamp = true;
    } else if (timestamp_of_currently_loaded_cacert->timezone ==
               downloaded_cacert_timestamp->timezone) {
      if (downloaded_cacert_timestamp->timestamp >=
          timestamp_of_currently_loaded_cacert->timestamp) {
        accept_new_timestamp = true;
      } else
        LOG_WARN(_yield, " Discarding outdated cacert");

    } else {
      const double difference_seconds =
          std::difftime(downloaded_cacert_timestamp->timestamp,
                        timestamp_of_currently_loaded_cacert->timestamp);

      constexpr double max_gap_between_two_timezones = 26 * 60 * 60;
      if (difference_seconds > max_gap_between_two_timezones) {
        // New timestamp is newer by more than 26 hours
        accept_new_timestamp = true;
      } else if (difference_seconds + max_gap_between_two_timezones >= 0) {
        LOG_WARN(_yield, " Accepting potentially outdated cacert with "
                         "mismatching timezones");
        accept_new_timestamp = true;
      } else
        LOG_WARN(_yield, " Discarding outdated cacert");
    }
    if (!accept_new_timestamp)
      continue;

    asio::ssl::context new_ctx{asio::ssl::context::tls_client};
    sys::error_code ec_load;
    new_ctx.add_certificate_authority(
        asio::const_buffer{downloaded_cert_data->data(),
                           downloaded_cert_data->size()},
        ec_load);
    if (ec_load) {
      LOG_ERROR(_yield,
                " Failed to load newly downloaded cacert.pem file: ", ec_load);
      continue;
    }

    if (auto handle =
            util::file_io::open_or_create(_yield.get_executor(), _tmp_file);
        handle.has_value()) {
      if (const auto res = util::file_io::truncate(*handle, 0);
          !res.has_value()) {
        LOG_ERROR(_yield, " Failed to truncate cacert.pem file: ", res.error());
        continue;
      }
      if (const auto write_result = util::file_io::write(
              *handle,
              asio::const_buffer{downloaded_cert_data->data(),
                                 downloaded_cert_data->size()},
              _yield);
          !write_result.has_value()) {
        LOG_ERROR(_yield,
                  " Failed to write cacert.pem file: ", write_result.error());
        continue;
      }
      handle->close();

      sys::error_code ec;
      fs::rename(_tmp_file, _cacert_file, ec);
      if (ec) {
        LOG_ERROR(_yield, " Failed to move cacert.pem tmp file: ", ec);
        continue;
      }
    } else {
      LOG_ERROR(_yield,
                " Failed to open cacert.pem for writing: ", handle.error());
      continue;
    }
    hash_of_currently_loaded_cacert = downloaded_checksum.value();
    timestamp_of_currently_loaded_cacert = downloaded_cacert_timestamp;

    LOG_INFO(_yield,
             " Updated cacert downloaded successfully."
             " Attempting to reload TLS context");

    on_update(std::move(new_ctx), _cacert_file.filename().string());
    success = true;
  }
}

} // namespace ouinet::ssl::ca_updater
