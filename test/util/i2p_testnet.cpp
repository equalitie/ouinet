#include "i2p_testnet.h"
#include "logger.h"
#include "util/async.h"
#include <boost/asio/ip/udp.hpp>
#include <boost/crc.hpp>
#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <optional>
#include <set>
#include <sstream>

namespace ouinet {

namespace {

using tcp = asio::ip::tcp;
using udp = asio::ip::udp;

const auto localhost = asio::ip::make_address_v4("127.0.0.1");

struct Router {
  // Passed to `I2pd::Config`, i2pd's own data dir is `root/datadir`
  fs::path root;
  bool floodfill;
  // Used by both NTCP2 (TCP) and SSU2 (UDP)
  uint16_t transport_port;
  uint16_t sam_udp_port;

  fs::path datadir() const { return root / "datadir"; }
  fs::path router_info_path() const { return datadir() / "router.info"; }
};

// Finds a port which is currently free for both TCP and UDP on localhost and
// is not in `used_ports`, then adds it to `used_ports`.
//
// The port is not held open, so it is only known to be free at the time of the
// call. `used_ports` ensures that ports picked for the testnet's routers (which
// only bind them later) are distinct from each other.
std::expected<uint16_t, sys::error_code>
find_free_port(asio::any_io_executor exec, std::set<uint16_t> &used_ports) {
  sys::error_code ec;

  for (int attempt = 0; attempt < 100; ++attempt) {
    tcp::acceptor acceptor(exec);
    acceptor.open(tcp::v4(), ec);
    if (!ec)
      acceptor.bind({localhost, 0}, ec);
    if (ec)
      return std::unexpected(ec);

    auto port = acceptor.local_endpoint().port();

    if (used_ports.contains(port))
      continue;

    udp::socket socket(exec);
    socket.open(udp::v4(), ec);
    if (!ec)
      socket.bind({localhost, port}, ec);
    if (!ec) {
      used_ports.insert(port);
      return port;
    }
  }

  return std::unexpected(asio::error::address_in_use);
}

std::expected<void, sys::error_code> write_file(const fs::path &path,
                                                std::string_view content) {
  fs::ofstream file(path, std::ios::binary | std::ios::trunc);
  file.write(content.data(), content.size());
  file.close();
  if (!file)
    return std::unexpected(make_error_code(sys::errc::io_error));
  return {};
}

std::optional<std::string> read_file(const fs::path &path) {
  fs::ifstream file(path, std::ios::binary);
  if (!file)
    return {};
  return std::string(std::istreambuf_iterator<char>(file), {});
}

// i2pd reads `<datadir>/i2pd.conf` when no `--conf` is given. Options passed
// by `I2pd::Config` on the command line take precedence over these. Some
// options (e.g. `nat`) can't be set to `false` on the command line, hence the
// config file.
std::string i2pd_conf(const Router &router, int net_id,
                      const fs::path &reseed_zip) {
  std::stringstream ss;
  ss << std::boolalpha << "netid = " << net_id << "\n"
     << "host = " << localhost << "\n"
     << "address4 = " << localhost << "\n"
     << "port = " << router.transport_port << "\n"
     << "ipv4 = true\n"
     << "ipv6 = false\n"
     << "nat = false\n"
     // Allow routers on 127.0.0.1, also in the same subnet within one tunnel
     << "reservedrange = false\n"
     << "floodfill = " << router.floodfill << "\n"
     << "bandwidth = X\n"
     << "\n"
     << "[reseed]\n"
     << "zipfile = " << reseed_zip.string() << "\n"
     << "\n"
     << "[sam]\n"
     << "address = " << localhost
     << "\n"
     // Must be set explicitly, i2pd defaults to SAM TCP port - 1 which
     // doesn't work with SAM TCP port 0.
     << "portudp = " << router.sam_udp_port << "\n"
     << "\n"
     << "[addressbook]\n"
     << "enabled = false\n";
  return ss.str();
}

void put_u16(std::string &out, uint16_t v) {
  out.push_back(char(v & 0xff));
  out.push_back(char(v >> 8));
}

void put_u32(std::string &out, uint32_t v) {
  put_u16(out, uint16_t(v & 0xffff));
  put_u16(out, uint16_t(v >> 16));
}

// Minimal ZIP archive with uncompressed entries, which is what i2pd accepts
// as a reseed file.
std::string
make_zip(const std::vector<std::pair<std::string, std::string>> &entries) {
  std::string out;
  std::string central;

  for (auto &[name, data] : entries) {
    boost::crc_32_type crc;
    crc.process_bytes(data.data(), data.size());
    uint32_t offset = out.size();

    // Fields shared by the local and central headers, starting with
    // "version needed to extract"
    std::string common;
    put_u16(common, 10);   // version needed to extract (1.0)
    put_u16(common, 0);    // flags
    put_u16(common, 0);    // compression method (stored)
    put_u16(common, 0);    // last mod time
    put_u16(common, 0x21); // last mod date (1980-01-01)
    put_u32(common, crc.checksum());
    put_u32(common, data.size()); // compressed size
    put_u32(common, data.size()); // uncompressed size
    put_u16(common, name.size());
    put_u16(common, 0); // extra field length

    put_u32(out, 0x04034b50);
    out += common;
    out += name;
    out += data;

    put_u32(central, 0x02014b50);
    put_u16(central, 10); // version made by
    central += common;
    put_u16(central, 0); // comment length
    put_u16(central, 0); // disk number
    put_u16(central, 0); // internal attributes
    put_u32(central, 0); // external attributes
    put_u32(central, offset);
    central += name;
  }

  uint32_t central_offset = out.size();
  out += central;

  put_u32(out, 0x06054b50);
  put_u16(out, 0); // this disk
  put_u16(out, 0); // disk with central directory
  put_u16(out, entries.size());
  put_u16(out, entries.size());
  put_u32(out, central.size());
  put_u32(out, central_offset);
  put_u16(out, 0); // comment length

  return out;
}

std::expected<void, sys::error_code>
write_config(const Router &router, int net_id, const fs::path &reseed_zip) {
  return write_file(router.datadir() / "i2pd.conf",
                    i2pd_conf(router, net_id, reseed_zip));
}

// Starts the router's i2pd process.
//
// The SAM UDP port was only known to be free when it was picked, so something
// else may have bound it since. i2pd then fails to start its SAM bridge, which
// `I2pd::start_exe` reports as `asio::error::fault`. In that case the router is
// restarted with a newly picked SAM UDP port. The transport port is never
// changed, as other routers learn it from the reseed file.
std::expected<I2pd, sys::error_code>
start_router(const fs::path &i2pd_exe, Router &router, int net_id,
             const fs::path &reseed_zip, std::set<uint16_t> &used_ports,
             Async yield) {
  static constexpr int max_attempts = 5;

  for (int attempt = 1;; ++attempt) {
    // SAM TCP port 0 lets the OS pick, `I2pd` learns the port from i2pd's log.
    auto i2pd = I2pd::start_exe(i2pd_exe, I2pd::Config(router.root, 0), yield);

    if (i2pd || i2pd.error() != asio::error::fault || attempt >= max_attempts)
      return i2pd;

    auto sam_udp_port = find_free_port(yield.get_executor(), used_ports);
    if (!sam_udp_port)
      return std::unexpected(sam_udp_port.error());

    LOG_DEBUG(yield.trace(), " Restarting i2pd with new SAM UDP port ",
              *sam_udp_port, " (was ", router.sam_udp_port, ")");

    router.sam_udp_port = *sam_udp_port;

    if (auto r = write_config(router, net_id, reseed_zip); !r)
      return std::unexpected(r.error());
  }
}

} // namespace

// static
std::expected<I2pTestnet, sys::error_code> I2pTestnet::start(Config config,
                                                             Async yield) {
  auto trace = yield.trace();

  if (!I2pd::is_start_exe_implemented()) {
    LOG_ERROR(trace, " I2P testnet requires ouinet built with WITH_I2PD_EXE");
    return std::unexpected(make_error_code(sys::errc::not_supported));
  }

  if (config.net_id == 2 || config.floodfill_count > config.router_count) {
    return std::unexpected(make_error_code(sys::errc::invalid_argument));
  }

  auto exec = yield.get_executor();
  auto reseed_zip = config.root_dir / "reseed.zip";

  sys::error_code ec;
  fs::create_directories(config.root_dir, ec);
  if (ec)
    return std::unexpected(ec);

  // The reseed file is only created once all routers have their router.info,
  // so routers started before that fail to reseed and stay idle.
  fs::remove(reseed_zip, ec);

  std::vector<Router> routers;
  std::set<uint16_t> used_ports;

  for (size_t i = 0; i < config.router_count; ++i) {
    auto transport_port = find_free_port(exec, used_ports);
    if (!transport_port)
      return std::unexpected(transport_port.error());

    auto sam_udp_port = find_free_port(exec, used_ports);
    if (!sam_udp_port)
      return std::unexpected(sam_udp_port.error());

    Router router{config.root_dir / ("router-" + std::to_string(i)),
                  i < config.floodfill_count, *transport_port, *sam_udp_port};

    fs::create_directories(router.datadir(), ec);
    if (ec)
      return std::unexpected(ec);

    if (auto r = write_config(router, config.net_id, reseed_zip); !r)
      return std::unexpected(r.error());

    routers.push_back(std::move(router));
  }

  // Start routers which don't have an identity yet, so they generate it.
  // i2pd saves router.info before it starts the SAM bridge.
  for (size_t i = 0; i < routers.size(); ++i) {
    if (fs::exists(routers[i].router_info_path()))
      continue;

    LOG_DEBUG(trace, " Generating identity of I2P testnet router ", i);

    auto i2pd = start_router(config.i2pd_exe_path, routers[i], config.net_id,
                             reseed_zip, used_ports,
                             yield.tag("router-" + std::to_string(i)));
    if (!i2pd)
      return std::unexpected(i2pd.error());
  }

  std::vector<std::pair<std::string, std::string>> router_infos;

  for (size_t i = 0; i < routers.size(); ++i) {
    auto router_info = read_file(routers[i].router_info_path());
    if (!router_info) {
      LOG_ERROR(trace, " Missing router.info of I2P testnet router ", i);
      return std::unexpected(
          make_error_code(sys::errc::no_such_file_or_directory));
    }
    router_infos.emplace_back("routerInfo-" + std::to_string(i) + ".dat",
                              std::move(*router_info));
  }

  if (auto r = write_file(reseed_zip, make_zip(router_infos)); !r)
    return std::unexpected(r.error());

  std::vector<I2pd> i2pds;

  for (size_t i = 0; i < routers.size(); ++i) {
    auto i2pd = start_router(config.i2pd_exe_path, routers[i], config.net_id,
                             reseed_zip, used_ports,
                             yield.tag("router-" + std::to_string(i)));
    if (!i2pd)
      return std::unexpected(i2pd.error());
    i2pds.push_back(std::move(*i2pd));
  }

  return I2pTestnet(std::move(i2pds));
}

asio::ip::tcp::endpoint I2pTestnet::sam_endpoint(size_t router) const {
  return _routers.at(router).sam_endpoint();
}

} // namespace ouinet
