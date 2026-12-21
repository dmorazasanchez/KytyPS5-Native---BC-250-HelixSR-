#include "common/abi.h"
#include "common/emulatorConfig.h"
#include "libs/errno.h"
#include "libs/network.h"
#include "loader/symbolDatabase.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace Libs::LibNet {
void InitNet_1_Net(Loader::SymbolDatabase *symbols);
}

namespace Libs::LibSsl {
void InitNet_1_Ssl(Loader::SymbolDatabase *symbols);
}

namespace {

namespace Network = Libs::Network;
using Network::Net::NetResolverInfo;

using StartNtoa = int(KYTY_SYSV_ABI *)(int, const char *, uint32_t *, int, int,
                                       int);
using StartNtoaMultipleRecords = int(KYTY_SYSV_ABI *)(int, const char *,
                                                      NetResolverInfo *, int,
                                                      int, int);
using SslGetMemoryPoolStats =
    int(KYTY_SYSV_ABI *)(int, Network::Net::NetMemoryPoolStats *);

class NetResolverTest : public testing::Test {
protected:
  void SetUp() override {
    Libs::LibNet::InitNet_1_Net(&symbols);
    ntoa = Function<StartNtoa>("Nd91WaWmG2w");
    multiple = Function<StartNtoaMultipleRecords>("RCCY01Xd+58");
    ASSERT_NE(ntoa, nullptr);
    ASSERT_NE(multiple, nullptr);
    Network::Initialize();
    rid = Network::Net::NetResolverCreate(
        "resolver", Network::Net::NetPoolCreate("net", 0x10000, 0), 0);
    ASSERT_GE(rid, 0);
  }

  void TearDown() override { Network::Shutdown(); }

  template <typename T> T Function(const char *nid) const {
    const auto *record = symbols.FindByNid(nid, Loader::SymbolType::Func);
    return record != nullptr ? reinterpret_cast<T>(record->vaddr) : nullptr;
  }

  Loader::SymbolDatabase symbols;
  StartNtoa ntoa = nullptr;
  StartNtoaMultipleRecords multiple = nullptr;
  int rid = -1;
};

TEST_F(NetResolverTest, MultipleRecordsStoresAddressLiteral) {
  NetResolverInfo info;
  std::memset(&info, 0xff, sizeof(info));
  ASSERT_EQ(multiple(rid, "10.1.2.3", &info, 0, 0, 0), 0);

  NetResolverInfo expected{};
  expected.addrs[0].addr = 0x0302010au;
  expected.addrs[0].af = 2;
  expected.records = 1;
  expected.dns4records = 1;
  EXPECT_EQ(std::memcmp(&info, &expected, sizeof(info)), 0);
}

TEST_F(NetResolverTest, MultipleRecordsResolvesHostName) {
  NetResolverInfo info{};
  ASSERT_EQ(multiple(rid, "localhost", &info, 0, 0, 0), 0);
  ASSERT_GE(info.records, 1);
  EXPECT_LE(info.records, 10);
  EXPECT_GE(info.dns4records, info.records);
  EXPECT_EQ(info.addrs[0].addr, 0x0100007fu);
  for (int i = 0; i < info.records; i++) {
    EXPECT_EQ(info.addrs[i].af, 2);
  }
}

TEST_F(NetResolverTest, MultipleRecordsRejectsBadArguments) {
  NetResolverInfo info{};
  EXPECT_EQ(multiple(rid, "10.1.2.3", nullptr, 0, 0, 0),
            Network::NET_ERROR_EINVAL);
  EXPECT_EQ(multiple(rid, nullptr, &info, 0, 0, 0), Network::NET_ERROR_EINVAL);
  EXPECT_EQ(multiple(rid + 1, "10.1.2.3", &info, 0, 0, 0),
            Network::NET_ERROR_EBADF);
}

TEST_F(NetResolverTest, NtoaStoresFirstAddress) {
  uint32_t addr = 0;
  ASSERT_EQ(ntoa(rid, "10.1.2.3", &addr, 0, 0, 0), 0);
  EXPECT_EQ(addr, 0x0302010au);
  ASSERT_EQ(ntoa(rid, "localhost", &addr, 0, 0, 0), 0);
  EXPECT_EQ(addr, 0x0100007fu);
}

TEST_F(NetResolverTest, BooleanSocketOptions) {
  const auto check = [](int family, int level, int option) {
    const int s = Network::Net::Socket(family, 1, 6);
    ASSERT_GE(s, 0);
    for (const int enabled : {1, 0}) {
      EXPECT_EQ(Network::Net::Setsockopt(s, level, option, &enabled, sizeof(enabled)), 0);
      int value = -1;
      uint32_t length = sizeof(value);
      EXPECT_EQ(Network::Net::Getsockopt(s, level, option, &value, &length), 0);
      EXPECT_EQ(value != 0, enabled != 0);
    }
    EXPECT_EQ(Network::Net::SocketClose(s), 0);
  };
  check(2, 0xffff, 0x4); // SO_REUSEADDR
  check(28, 41, 27);     // IPV6_V6ONLY
}

// KYTY_NET_OFFLINE_ISOLATE is read once per process: run this binary once without it and once with
// KYTY_NET_OFFLINE_ISOLATE=1; each run checks its own case and skips the other.
bool OfflineIsolateEnv() {
  const char *v = std::getenv("KYTY_NET_OFFLINE_ISOLATE");
  return v != nullptr && v[0] == '1';
}

TEST_F(NetResolverTest, OfflineIsolationOffByDefault) {
  if (OfflineIsolateEnv()) {
    GTEST_SKIP() << "KYTY_NET_OFFLINE_ISOLATE=1 is set";
  }
  ASSERT_FALSE(Config::IsNetworkConnected());

  // Unset: a wildcard bind stays a wildcard bind while offline, as before the isolation.
  const int udp = Network::Net::Socket(2, 2, 0);
  ASSERT_GE(udp, 0);
  std::array<uint8_t, 16> any_addr{16, 2, 0, 0, 0, 0, 0, 0};
  EXPECT_EQ(Network::Net::Bind(udp, any_addr.data(), any_addr.size()), 0);
  std::array<uint8_t, 16> bound_addr{};
  uint32_t bound_len = bound_addr.size();
  EXPECT_EQ(Network::Net::Getsockname(udp, bound_addr.data(), &bound_len), 0);
  EXPECT_EQ(bound_addr[4], 0);
  EXPECT_EQ(bound_addr[5], 0);
  EXPECT_EQ(bound_addr[6], 0);
  EXPECT_EQ(bound_addr[7], 0);
  EXPECT_EQ(Network::Net::SocketClose(udp), 0);
}

TEST_F(NetResolverTest, OfflineBlocksExternalDnsAndSockets) {
  if (!OfflineIsolateEnv()) {
    GTEST_SKIP() << "needs KYTY_NET_OFFLINE_ISOLATE=1";
  }
  ASSERT_FALSE(Config::IsNetworkConnected());

  NetResolverInfo info{};
  EXPECT_EQ(multiple(rid, "example.com", &info, 0, 0, 0),
            Network::NET_ERROR_ENETDOWN);
  EXPECT_EQ(info.records, 0);

  uint32_t addr = 0;
  EXPECT_EQ(ntoa(rid, "api.example.com", &addr, 0, 0, 0),
            Network::NET_ERROR_ENETDOWN);

  const int tcp = Network::Net::Socket(2, 1, 6);
  ASSERT_GE(tcp, 0);
  const std::array<uint8_t, 16> remote_https{16, 2, 0x01, 0xbb, 198, 51, 100, 1};
  EXPECT_EQ(Network::Net::Connect(tcp, remote_https.data(), remote_https.size()), -1);
  EXPECT_EQ(*Libs::Posix::GetErrorAddr(), Libs::Posix::POSIX_ENETUNREACH);
  EXPECT_EQ(Network::Net::SocketClose(tcp), 0);

  const int udp = Network::Net::Socket(2, 2, 0);
  ASSERT_GE(udp, 0);
  // Wildcard bind is constrained to 127.0.0.1 while offline so no LAN port is exposed.
  std::array<uint8_t, 16> any_addr{16, 2, 0, 0, 0, 0, 0, 0};
  EXPECT_EQ(Network::Net::Bind(udp, any_addr.data(), any_addr.size()), 0);
  std::array<uint8_t, 16> bound_addr{};
  uint32_t bound_len = bound_addr.size();
  EXPECT_EQ(Network::Net::Getsockname(udp, bound_addr.data(), &bound_len), 0);
  EXPECT_EQ(bound_addr[4], 127);
  EXPECT_EQ(bound_addr[5], 0);
  EXPECT_EQ(bound_addr[6], 0);
  EXPECT_EQ(bound_addr[7], 1);

  // Explicit non-loopback bind is rejected while offline.
  const int udp2 = Network::Net::Socket(2, 2, 0);
  ASSERT_GE(udp2, 0);
  const std::array<uint8_t, 16> non_loopback{16, 2, 0, 0, 198, 51, 100, 1};
  EXPECT_EQ(Network::Net::Bind(udp2, non_loopback.data(), non_loopback.size()), -1);
  EXPECT_EQ(*Libs::Posix::GetErrorAddr(), Libs::Posix::POSIX_ENETDOWN);
  EXPECT_EQ(Network::Net::SocketClose(udp2), 0);

  // UPnP SSDP multicast 239.255.255.250:1900 sendto is blocked while offline.
  const std::array<uint8_t, 16> ssdp{16, 2, 0x07, 0x6c, 239, 255, 255, 250};
  const char probe[] = "M-SEARCH * HTTP/1.1\r\n";
  EXPECT_EQ(Network::Net::Sendto(udp, probe, sizeof(probe) - 1, 0, ssdp.data(), ssdp.size()), -1);
  EXPECT_EQ(*Libs::Posix::GetErrorAddr(), Libs::Posix::POSIX_ENETUNREACH);
  EXPECT_EQ(Network::Net::SocketClose(udp), 0);
}

TEST_F(NetResolverTest, SslMemoryPoolStatsReportInitPoolSize) {
  Libs::LibSsl::InitNet_1_Ssl(&symbols);
  const auto get_stats = Function<SslGetMemoryPoolStats>("-PoIzr3PEk0");
  ASSERT_NE(get_stats, nullptr);
  const int ssl = Network::Ssl::SslInit(0x24000);
  Network::Net::NetMemoryPoolStats stats;
  std::memset(&stats, 0xff, sizeof(stats));
  ASSERT_EQ(get_stats(ssl, &stats), 0);
  EXPECT_EQ(stats.pool_size, 0x24000u);
  EXPECT_EQ(stats.max_inuse_size, 0u);
  EXPECT_EQ(stats.current_inuse_size, 0u);
  EXPECT_EQ(stats.reserved, 0);
  ASSERT_EQ(Network::Ssl::SslTerm(ssl), 0);
  EXPECT_EQ(get_stats(ssl, nullptr), Network::SSL_ERROR_INVALID_VALUE);
  EXPECT_EQ(get_stats(ssl, &stats), Network::SSL_ERROR_INVALID_ID);
  EXPECT_EQ(stats.pool_size, 0u);
}

TEST_F(NetResolverTest, OfflineBlocksExternalDnsAndSockets) {
  ASSERT_FALSE(Config::IsNetworkConnected());

  NetResolverInfo info{};
  EXPECT_EQ(multiple(rid, "example.com", &info, 0, 0, 0),
            Network::NET_ERROR_ENETDOWN);
  EXPECT_EQ(info.records, 0);

  uint32_t addr = 0;
  EXPECT_EQ(ntoa(rid, "api.example.com", &addr, 0, 0, 0),
            Network::NET_ERROR_ENETDOWN);

  const int tcp = Network::Net::Socket(2, 1, 6);
  ASSERT_GE(tcp, 0);
  const std::array<uint8_t, 16> remote_https{16, 2, 0x01, 0xbb, 198, 51, 100, 1};
  EXPECT_EQ(Network::Net::Connect(tcp, remote_https.data(), remote_https.size()), -1);
  EXPECT_EQ(*Libs::Posix::GetErrorAddr(), Libs::Posix::POSIX_ENETUNREACH);
  EXPECT_EQ(Network::Net::SocketClose(tcp), 0);

  const int udp = Network::Net::Socket(2, 2, 0);
  ASSERT_GE(udp, 0);
  // Wildcard bind is constrained to 127.0.0.1 while offline so no LAN port is exposed.
  std::array<uint8_t, 16> any_addr{16, 2, 0, 0, 0, 0, 0, 0};
  EXPECT_EQ(Network::Net::Bind(udp, any_addr.data(), any_addr.size()), 0);
  std::array<uint8_t, 16> bound_addr{};
  uint32_t bound_len = bound_addr.size();
  EXPECT_EQ(Network::Net::Getsockname(udp, bound_addr.data(), &bound_len), 0);
  EXPECT_EQ(bound_addr[4], 127);
  EXPECT_EQ(bound_addr[5], 0);
  EXPECT_EQ(bound_addr[6], 0);
  EXPECT_EQ(bound_addr[7], 1);

  // Explicit non-loopback bind is rejected while offline.
  const int udp2 = Network::Net::Socket(2, 2, 0);
  ASSERT_GE(udp2, 0);
  const std::array<uint8_t, 16> non_loopback{16, 2, 0, 0, 198, 51, 100, 1};
  EXPECT_EQ(Network::Net::Bind(udp2, non_loopback.data(), non_loopback.size()), -1);
  EXPECT_EQ(*Libs::Posix::GetErrorAddr(), Libs::Posix::POSIX_ENETDOWN);
  EXPECT_EQ(Network::Net::SocketClose(udp2), 0);

  // UPnP SSDP multicast 239.255.255.250:1900 sendto is blocked while offline.
  const std::array<uint8_t, 16> ssdp{16, 2, 0x07, 0x6c, 239, 255, 255, 250};
  const char probe[] = "M-SEARCH * HTTP/1.1\r\n";
  EXPECT_EQ(Network::Net::Sendto(udp, probe, sizeof(probe) - 1, 0, ssdp.data(), ssdp.size()), -1);
  EXPECT_EQ(*Libs::Posix::GetErrorAddr(), Libs::Posix::POSIX_ENETUNREACH);
  EXPECT_EQ(Network::Net::SocketClose(udp), 0);
}

} // namespace

int main(int argc, char **argv) {
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
