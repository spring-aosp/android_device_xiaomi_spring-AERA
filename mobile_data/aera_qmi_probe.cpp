/*
 * Copyright (C) 2026 AERA Recovery Project contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Development tool for the spring cellular provider. Reads the modem state
 * through QMI and prints it. It never verifies a PIN or starts a data call.
 *
 *   aera-qmi-probe [all|dms|uim|nas]
 *   aera-qmi-probe raw <service> <message id, hex> [<tlv type, hex>=<value hex>...]
 */
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <string>
#include <vector>

#include "netcfg.h"
#include "qmi_services.h"

using namespace aera::qmi;
namespace net = aera::net;

namespace {

std::string Hex(const std::vector<uint8_t> &v) {
  std::string s;
  char two[4];
  for (uint8_t b : v) {
    snprintf(two, sizeof(two), "%02x", b);
    s += two;
  }
  return s;
}

void Fail(const char *what, const std::string &error) {
  printf("  %s: %s\n", what, error.c_str());
}

bool OpenService(Client &c, uint32_t service, const char *name) {
  std::string error;
  if (!c.Open(service, 4000, &error)) {
    printf("%s: %s\n", name, error.c_str());
    return false;
  }
  return true;
}

void Dms() {
  printf("DMS\n");
  Client c;
  if (!OpenService(c, kDms, "DMS")) return;
  std::string error;
  uint8_t mode = 0;
  if (DmsGetOperatingMode(c, &mode, &error)) printf("  operating mode: %u (%s)\n", mode, DmsModeName(mode));
  else Fail("operating mode", error);
}

void Uim() {
  printf("UIM\n");
  Client c;
  if (!OpenService(c, kUim, "UIM")) return;
  std::string error;
  UimStatus status;
  if (!UimGetCardStatus(c, &status, &error)) {
    Fail("card status", error);
    return;
  }
  printf("  primary session: slot %d app %d\n", status.primary_slot, status.primary_app);
  for (size_t s = 0; s < status.slots.size(); s++) {
    const UimSlot &slot = status.slots[s];
    printf("  slot %zu: card %s", s + 1, UimCardStateName(slot.card_state));
    if (slot.card_state == 2) printf(" (error code %u)", slot.error);
    printf("\n");
    for (const UimApp &app : slot.apps) {
      printf("    app %s: %s, PIN1 state %u, PIN retries %u, PUK retries %u, aid %s\n",
             UimAppTypeName(app.type), UimAppStateName(app.state), app.pin1_state,
             app.pin1_retries, app.puk1_retries, Hex(app.aid).c_str());
    }
  }
}

void Nas() {
  printf("NAS\n");
  Client c;
  if (!OpenService(c, kNas, "NAS")) return;
  std::string error;
  NasServing serving;
  if (NasGetServingSystem(c, &serving, &error)) {
    static const char *const reg[] = {"not registered", "registered", "searching", "denied", "unknown"};
    printf("  registration: %s, CS %u, PS %u\n",
           reg[serving.registration < 5 ? serving.registration : 4], serving.cs_attach,
           serving.ps_attach);
    for (uint8_t radio : serving.radios)
      printf("  radio interface: %u %s\n", radio, NasRadioName(radio));
    if (serving.mcc) printf("  network: %03u-%02u \"%s\"%s\n", serving.mcc, serving.mnc,
                            serving.operator_name.c_str(), serving.roaming ? " (roaming)" : "");
  } else {
    Fail("serving system", error);
  }
  NasSignal signal;
  if (NasGetSignal(c, &signal, &error)) {
    if (signal.valid) printf("  signal: %d dBm on %u %s, %d bars\n", signal.dbm, signal.radio,
                             NasRadioName(signal.radio), SignalBars(signal));
    else printf("  signal: none reported\n");
  } else {
    Fail("signal", error);
  }
}

bool ParseHex(const char *text, std::vector<uint8_t> *out) {
  const size_t n = strlen(text);
  if (n % 2) return false;
  for (size_t i = 0; i < n; i += 2) {
    char pair[3] = {text[i], text[i + 1], 0};
    char *end = nullptr;
    const long v = strtol(pair, &end, 16);
    if (*end) return false;
    out->push_back(static_cast<uint8_t>(v));
  }
  return true;
}

int Raw(int argc, char **argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: raw <service> <message id hex> [<tlv type hex>=<value hex>...]\n");
    return 2;
  }
  const uint32_t service = static_cast<uint32_t>(strtoul(argv[2], nullptr, 0));
  Request req(static_cast<uint16_t>(strtoul(argv[3], nullptr, 16)));
  for (int i = 4; i < argc; i++) {
    char *eq = strchr(argv[i], '=');
    std::vector<uint8_t> value;
    if (!eq || !ParseHex(eq + 1, &value)) {
      fprintf(stderr, "bad tlv: %s\n", argv[i]);
      return 2;
    }
    req.Raw(static_cast<uint8_t>(strtoul(argv[i], nullptr, 16)), value.data(), value.size());
  }
  Client c;
  std::string error;
  if (!c.Open(service, 4000, &error)) {
    printf("%s\n", error.c_str());
    return 1;
  }
  Message m;
  if (!c.Call(req, &m, 5000, &error)) {
    printf("%s\n", error.c_str());
    return 1;
  }
  printf("result %u error %u, %zu TLVs\n", m.result, m.error, m.tlvs.size());
  for (const Tlv &t : m.tlvs) printf("  tlv 0x%02x (%zu): %s\n", t.type, t.value.size(), Hex(t.value).c_str());
  return 0;
}

// ---- datacall: the whole data path, step by step ------------------------------

constexpr const char *kRealDev = "rmnet_ipa0";
constexpr const char *kLinkName = "rmnet_data0";
constexpr uint16_t kMux = 1;
constexpr uint32_t kRmnetFlags = 0xbc000071u;  // same word as data_path.h

bool Step(const char *what, bool ok, const std::string &error) {
  printf("  %-34s %s%s%s\n", what, ok ? "ok" : "FAILED", ok || error.empty() ? "" : ": ",
         ok ? "" : error.c_str());
  return ok;
}

uint64_t Counter(const std::string &dev, const char *name) {
  const std::string path = "/sys/class/net/" + dev + "/statistics/" + name;
  FILE *f = fopen(path.c_str(), "r");
  if (!f) return 0;
  unsigned long long v = 0;
  if (fscanf(f, "%llu", &v) != 1) v = 0;
  fclose(f);
  return v;
}

void BindDevice(int fd, const char *dev) { setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, strlen(dev) + 1); }

// One DNS question for example.com to the given server, sent out of `dev`.
bool DnsQuery(const char *dev, uint32_t server_host_order, int timeout_ms, int64_t *ms) {
  const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  BindDevice(fd, dev);
  static const uint8_t query[] = {0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0, 7, 'e', 'x', 'a',
                                  'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0, 1, 0, 1};
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(53);
  to.sin_addr.s_addr = htonl(server_host_order);
  const int64_t start = NowMs();
  bool ok = sendto(fd, query, sizeof(query), 0, reinterpret_cast<sockaddr *>(&to), sizeof(to)) ==
            static_cast<ssize_t>(sizeof(query));
  if (ok) {
    pollfd p{fd, POLLIN, 0};
    uint8_t reply[512];
    ok = poll(&p, 1, timeout_ms) > 0 && recv(fd, reply, sizeof(reply), 0) >= 12 && reply[0] == 0x12 &&
         reply[1] == 0x34 && (reply[6] | reply[7]) != 0;
  }
  *ms = NowMs() - start;
  close(fd);
  return ok;
}

bool TcpConnect(const char *dev, uint32_t host_order, uint16_t port, int timeout_ms, int64_t *ms) {
  const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return false;
  BindDevice(fd, dev);
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  to.sin_addr.s_addr = htonl(host_order);
  const int64_t start = NowMs();
  bool ok = false;
  if (connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof(to)) == 0 || errno == EINPROGRESS) {
    pollfd p{fd, POLLOUT, 0};
    int err = 0;
    socklen_t len = sizeof(err);
    ok = poll(&p, 1, timeout_ms) > 0 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0;
  }
  *ms = NowMs() - start;
  close(fd);
  return ok;
}

// aera-qmi-probe datacall <apn> [seconds to hold]
int DataCall(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: datacall <apn> [hold seconds]\n");
    return 2;
  }
  const std::string apn = argv[2];
  const int hold = argc > 3 ? atoi(argv[3]) : 20;
  std::string e;
  printf("data call, APN \"%s\"\n", apn.c_str());

  // The modem has to be online and registered before it can open a data call.
  Client dms, nas;
  if (!Step("DMS service", dms.Open(kDms, 5000, &e), e)) return 1;
  uint8_t mode = 0;
  if (!DmsGetOperatingMode(dms, &mode, &e) || mode != kModeOnline) {
    if (!Step("operating mode: online", DmsSetOperatingMode(dms, kModeOnline, &e), e)) return 1;
  }
  if (!Step("NAS service", nas.Open(kNas, 5000, &e), e)) return 1;
  NasServing serving;
  for (int i = 0; i < 45; i++) {
    if (NasGetServingSystem(nas, &serving, &e) && serving.registration == 1 && serving.ps_attach == 1) break;
    usleep(1000 * 1000);
  }
  printf("  registration %u, PS attach %u, %s \"%s\"\n", serving.registration, serving.ps_attach,
         serving.radios.empty() ? "" : NasRadioName(serving.radios[0]), serving.operator_name.c_str());
  if (serving.registration != 1 || serving.ps_attach != 1) {
    printf("  not registered for data\n");
    return 1;
  }

  net::RmnetExt ext{};
  ext.extended_ioctl = net::kExtGetEpid;
  if (net::IpaIoctl(kRealDev, &ext, &e)) printf("  rmnet_ipa endpoint id: %u\n", ext.u.data);
  else Step("rmnet_ipa0 present", false, e);
  const uint32_t epid = ext.u.data;
  ext = {};
  ext.extended_ioctl = net::kExtGetEpPair;
  uint32_t consumer_pipe = 0, producer_pipe = 0;
  if (net::IpaIoctl(kRealDev, &ext, &e)) {
    consumer_pipe = ext.u.ep_pair.consumer_pipe;
    producer_pipe = ext.u.ep_pair.producer_pipe;
    printf("  rmnet_ipa pipes: consumer %u, producer %u\n", consumer_pipe, producer_pipe);
  }
  // The modem is told about the AP's pipes and its data format first. The
  // IPA pipes are configured at the end, once the link exists, which is also
  // what makes the driver tell the modem about the downlink pipe.
  Client dpm;
  if (!Step("DPM service", dpm.Open(kDpm, 5000, &e), e)) return 1;
  if (!Step("DPM open port", DpmOpenPort(dpm, kEndpointEmbedded, epid, consumer_pipe, producer_pipe, &e), e))
    return 1;

  Client wda;
  WdaFormat want, applied;
  want.endpoint_iface = epid;
  if (getenv("AERA_QMAP_V1")) {  // experiment: plain QMAP, no checksum offload
    want.ul_protocol = want.dl_protocol = 5;
    want.dl_max_datagrams = 10;
    want.ul_max_datagrams = want.ul_max_size = 0;
  }
  if (!Step("WDA service", wda.Open(kWda, 5000, &e), e)) return 1;
  if (Step("modem data format (QMAP)", WdaSetDataFormat(wda, want, &applied, &e), e))
    printf("    link layer %u, UL %u, DL %u, DL datagrams %u, DL size %u\n", applied.link_layer,
           applied.ul_protocol, applied.dl_protocol, applied.dl_max_datagrams, applied.dl_max_size);
  else
    return 1;

  Client wds;
  if (!Step("WDS service", wds.Open(kWds, 5000, &e), e)) return 1;
  if (!Step("bind mux data port", WdsBindMuxDataPort(wds, kEndpointEmbedded, epid, static_cast<uint8_t>(kMux), &e), e)) return 1;
  if (!Step("IP family 4", WdsSetIpFamily(wds, 4, &e), e)) return 1;
  WdsStart start;
  if (!Step("start network", WdsStartNetwork(wds, apn, 4, &start, &e), e)) return 1;
  printf("    packet data handle 0x%08x\n", start.handle);
  WdsSettings s;
  uint8_t status = 0;
  WdsGetPacketStatus(wds, &status, &e);
  printf("  packet status: %u\n", status);
  if (!Step("current settings", WdsGetSettings(wds, &s, &e), e)) return 1;
  printf("    address %s/%d gateway %s dns %s %s mtu %u apn \"%s\"\n", Ipv4Text(s.address).c_str(),
         net::PrefixLength(s.mask), Ipv4Text(s.gateway).c_str(), Ipv4Text(s.dns1).c_str(),
         Ipv4Text(s.dns2).c_str(), s.mtu, s.apn.c_str());

  net::Netlink nl;
  const int real = net::LinkIndex(kRealDev);
  if (!Step("rmnet_ipa0 link", real > 0, "no such interface")) return 1;
  if (!Step("rmnet link", net::CreateRmnet(nl, kLinkName, real, kMux, kRmnetFlags, 0xffffffffu, &e), e)) return 1;
  const int link = net::LinkIndex(kLinkName);
  const int prefix = net::PrefixLength(s.mask) ? net::PrefixLength(s.mask) : 32;
  bool ok = Step("rmnet_ipa0 up", net::SetLink(nl, real, true, 0, &e), e);
  ok = ok && Step("link up", net::SetLink(nl, link, true, s.mtu ? static_cast<int>(s.mtu) : 0, &e), e);
  ok = ok && Step("address", net::AddAddress4(nl, link, htonl(s.address), prefix, &e), e);

  // The IPA pipes come last: uplink with MAP, aggregation, muxing and
  // checksum offload, downlink with de-aggregation and 16 KiB x 32 packet
  // aggregation (this also switches the per-packet status header off).
  ext = {};
  ext.extended_ioctl = net::kExtSetEgressFormat;
  ext.u.data = net::kEgressMap | net::kEgressAggregation | net::kEgressMuxing | net::kEgressChecksum;
  ok = ok && Step("IPA uplink format", net::IpaIoctl(kRealDev, &ext, &e), e);
  ext = {};
  ext.extended_ioctl = net::kExtSetIngressFormat;
  ext.u.data = net::kIngressMap | net::kIngressDeaggregation | net::kIngressDemuxing | net::kIngressChecksum |
               net::kIngressAggData;
  ext.u.ingress.agg_size = 16384;
  ext.u.ingress.agg_count = 32;
  ok = ok && Step("IPA downlink format", net::IpaIoctl(kRealDev, &ext, &e), e);
  ext = {};
  ext.extended_ioctl = net::kExtAddMuxChannel;
  ext.u.mux.mux_id = kMux;
  snprintf(ext.u.mux.vchannel_name, sizeof(ext.u.mux.vchannel_name), "%s", kLinkName);
  ok = ok && Step("IPA mux channel", net::IpaIoctl(kRealDev, &ext, &e), e);
  // A raw-IP link has no ARP, so a default route out of the device is enough.
  ok = ok && Step("default route", net::DefaultRoute4(nl, true, link, 0, 300, &e), e);

  const bool hold_only = argc > 4 && std::string(argv[4]) == "hold";
  const bool watch = argc > 4 && std::string(argv[4]) == "watch";
  if (ok && watch) {
    // The real device has to be up for packets to leave. Then one probe packet
    // and one set of counters every few seconds, from both ends of the link.
    net::SetLink(nl, net::LinkIndex(kRealDev), true, 0, nullptr);
    printf("  watching for %d s (modem counters, IPA counters, link counters)\n", hold);
    const int64_t end = NowMs() + hold * 1000;
    for (int round = 0; NowMs() < end; round++) {
      int64_t ms = 0;
      const uint32_t server = round % 2 ? 0x01010101u : s.dns1;
      const bool answered = DnsQuery(kLinkName, server, 3000, &ms);
      WdsStats st;
      WdsGetPacketStats(wds, &st, &e);
      std::string ipa;
      if (FILE *f = fopen("/sys/kernel/debug/ipa/stats", "r")) {
        char line[160];
        while (fgets(line, sizeof(line), f))
          if (!strncmp(line, "hw_tx=", 6) || !strncmp(line, "wan_rx=", 7) || !strncmp(line, "tx_compl=", 9)) {
            line[strcspn(line, "\n")] = 0;
            ipa += std::string(line) + " ";
          }
        fclose(f);
      }
      printf("  [%2d] dns %-15s %s | modem tx %u rx %u (err %u/%u, drop %u/%u) bytes %llu/%llu | ipa %s| link rx %llu tx %llu, real rx %llu tx %llu\n",
             round, Ipv4Text(server).c_str(), answered ? "ANSWERED" : "no answer", st.tx_packets, st.rx_packets,
             st.tx_errors, st.rx_errors, st.tx_dropped, st.rx_dropped, static_cast<unsigned long long>(st.tx_bytes),
             static_cast<unsigned long long>(st.rx_bytes), ipa.c_str(),
             static_cast<unsigned long long>(Counter(kLinkName, "rx_packets")),
             static_cast<unsigned long long>(Counter(kLinkName, "tx_packets")),
             static_cast<unsigned long long>(Counter(kRealDev, "rx_packets")),
             static_cast<unsigned long long>(Counter(kRealDev, "tx_packets")));
      usleep(2000 * 1000);
    }
  } else if (ok && hold_only) {
    printf("  holding the call for %d s without traffic\n", hold);
    for (int i = 0; i < hold; i++) usleep(1000 * 1000);
  } else if (ok) {
    printf("  traffic test (%d s):\n", hold);
    const uint32_t dns[] = {s.dns1, s.dns2, 0x08080808u, 0x01010101u};
    for (int round = 0; round < (hold > 0 ? 3 : 0); round++) {
      for (uint32_t server : dns) {
        if (!server) continue;
        int64_t ms = 0;
        const bool ok_dns = DnsQuery(kLinkName, server, 4000, &ms);
        printf("    DNS %-15s %s (%lld ms)\n", Ipv4Text(server).c_str(), ok_dns ? "answered" : "no answer",
               static_cast<long long>(ms));
        if (ok_dns) break;
      }
      int64_t ms = 0;
      const bool ok_tcp = TcpConnect(kLinkName, 0x01010101u, 443, 5000, &ms);
      printf("    TCP 1.1.1.1:443       %s (%lld ms)\n", ok_tcp ? "connected" : "failed", static_cast<long long>(ms));
      printf("    counters: data rx %llu tx %llu packets, ipa rx %llu tx %llu\n",
             static_cast<unsigned long long>(Counter(kLinkName, "rx_packets")),
             static_cast<unsigned long long>(Counter(kLinkName, "tx_packets")),
             static_cast<unsigned long long>(Counter(kRealDev, "rx_packets")),
             static_cast<unsigned long long>(Counter(kRealDev, "tx_packets")));
      if (round < 2) usleep(hold * 1000 * 1000 / 3);
    }
  }

  printf("  tearing down\n");
  net::DefaultRoute4(nl, false, link, 0, 300, nullptr);
  net::FlushAddresses4(nl, link, htonl(s.address), prefix);
  net::SetLink(nl, link, false, 0, nullptr);
  Step("stop network", WdsStopNetwork(wds, start.handle, &e), e);
  return ok ? 0 : 1;
}

// aera-qmi-probe dns <device> <a.b.c.d>: one question, with the counters around it
int OneDns(int argc, char **argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: dns <device> <a.b.c.d>\n");
    return 2;
  }
  unsigned a = 0, b = 0, c = 0, d = 0;
  if (sscanf(argv[3], "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 2;
  const uint32_t server = (a << 24) | (b << 16) | (c << 8) | d;
  printf("  before: %s rx %llu tx %llu, %s rx %llu tx %llu\n", argv[2],
         static_cast<unsigned long long>(Counter(argv[2], "rx_packets")),
         static_cast<unsigned long long>(Counter(argv[2], "tx_packets")), kRealDev,
         static_cast<unsigned long long>(Counter(kRealDev, "rx_packets")),
         static_cast<unsigned long long>(Counter(kRealDev, "tx_packets")));
  int64_t ms = 0;
  const bool ok = DnsQuery(argv[2], server, 4000, &ms);
  printf("  DNS %s: %s (%lld ms)\n", argv[3], ok ? "answered" : "no answer", static_cast<long long>(ms));
  printf("  after:  %s rx %llu tx %llu, %s rx %llu tx %llu\n", argv[2],
         static_cast<unsigned long long>(Counter(argv[2], "rx_packets")),
         static_cast<unsigned long long>(Counter(argv[2], "tx_packets")), kRealDev,
         static_cast<unsigned long long>(Counter(kRealDev, "rx_packets")),
         static_cast<unsigned long long>(Counter(kRealDev, "tx_packets")));
  return ok ? 0 : 1;
}

}  // namespace

// pubip <device> <local address>: the public address lookup the AERA UI does
int PubIp(int argc, char **argv) {
  if (argc < 4) return 2;
  static const uint8_t query[] = {0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0, 4, 'm', 'y', 'i', 'p', 7, 'o', 'p', 'e', 'n', 'd',
                                  'n', 's', 3, 'c', 'o', 'm', 0, 0, 1, 0, 1};
  for (const char *server : {"208.67.222.222", "208.67.220.220"}) {
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    sockaddr_in local{}, remote{};
    local.sin_family = remote.sin_family = AF_INET;
    remote.sin_port = htons(53);
    inet_pton(AF_INET, argv[3], &local.sin_addr);
    inet_pton(AF_INET, server, &remote.sin_addr);
    const int dev = setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, argv[2], strlen(argv[2]) + 1);
    const int dev_errno = errno;
    const int bound = bind(fd, reinterpret_cast<sockaddr *>(&local), sizeof(local));
    const int bound_errno = errno;
    const int joined = connect(fd, reinterpret_cast<sockaddr *>(&remote), sizeof(remote));
    const ssize_t sent = send(fd, query, sizeof(query), 0);
    pollfd p{fd, POLLIN, 0};
    uint8_t reply[512];
    const int ready = poll(&p, 1, 1200);
    const ssize_t n = ready > 0 ? recv(fd, reply, sizeof(reply), 0) : -1;
    printf("  %s: bindtodevice %d (%s), bind %d (%s), connect %d, sent %zd, poll %d, recv %zd", server, dev,
           dev ? strerror(dev_errno) : "ok", bound, bound ? strerror(bound_errno) : "ok", joined, sent, ready, n);
    if (n >= 4) printf(", address %u.%u.%u.%u", reply[n - 4], reply[n - 3], reply[n - 2], reply[n - 1]);
    printf("\n");
    close(fd);
  }
  return 0;
}

// send <command...>: one command to aera-cellular-provider, the way AERA does
int Send(int argc, char **argv) {
  std::string command;
  for (int i = 2; i < argc; i++) command += (i > 2 ? " " : "") + std::string(argv[i]);
  const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  sockaddr_un to{};
  to.sun_family = AF_UNIX;
  snprintf(to.sun_path, sizeof(to.sun_path), "/dev/socket/aera-cellular");
  if (fd < 0 || connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof(to)) != 0) {
    printf("cannot connect: %s\n", strerror(errno));
    return 1;
  }
  send(fd, command.data(), command.size(), 0);
  pollfd p{fd, POLLIN, 0};
  char reply[1024];
  if (poll(&p, 1, 70000) <= 0) {
    printf("no reply\n");
    return 1;
  }
  const ssize_t n = recv(fd, reply, sizeof(reply) - 1, 0);
  printf("%.*s\n", n > 0 ? static_cast<int>(n) : 0, reply);
  close(fd);
  return 0;
}

int main(int argc, char **argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  const std::string cmd = argc > 1 ? argv[1] : "all";
  if (cmd == "raw") return Raw(argc, argv);
  if (cmd == "datacall") return DataCall(argc, argv);
  if (cmd == "send") return Send(argc, argv);
  if (cmd == "pubip") return PubIp(argc, argv);
  if (cmd == "dns") return OneDns(argc, argv);
  if (cmd != "all" && cmd != "dms" && cmd != "uim" && cmd != "nas") {
    fprintf(stderr, "usage: aera-qmi-probe [all|dms|uim|nas] | raw <service> <id> [type=value...] | datacall <apn> [seconds [hold]] | dns <device> <ip>\n");
    return 2;
  }
  if (cmd == "all" || cmd == "dms") Dms();
  if (cmd == "all" || cmd == "uim") Uim();
  if (cmd == "all" || cmd == "nas") Nas();
  return 0;
}
