/*
 * Copyright (C) 2026 AERA Recovery Project contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Network plumbing for the cellular data path: the IPA driver's rmnet_ipa
 * ioctls, and rtnetlink calls for the rmnet link, its address and its route.
 * The ioctl structures are copied from the kernel's msm_rmnet.h, which is not
 * part of the bionic headers.
 */
#pragma once

#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <string>
#include <vector>

namespace aera::net {

// ---- rmnet_ipa: the AP side of the IPA data pipes ---------------------------

constexpr unsigned long kRmnetIoctlExtended = 0x89FD;
constexpr uint32_t kExtGetEpid = 0x0003;
constexpr uint32_t kExtAddMuxChannel = 0x0005;
constexpr uint32_t kExtSetEgressFormat = 0x0006;
constexpr uint32_t kExtSetIngressFormat = 0x0007;
constexpr uint32_t kExtGetEpPair = 0x0010;

constexpr uint32_t kEgressMap = 1u << 1;
constexpr uint32_t kEgressAggregation = 1u << 2;
constexpr uint32_t kEgressMuxing = 1u << 3;
constexpr uint32_t kEgressChecksum = 1u << 4;
constexpr uint32_t kIngressMap = 1u << 1;
constexpr uint32_t kIngressDeaggregation = 1u << 2;
constexpr uint32_t kIngressDemuxing = 1u << 3;
constexpr uint32_t kIngressChecksum = 1u << 4;
constexpr uint32_t kIngressAggData = 1u << 5;

struct RmnetExt {
  uint32_t extended_ioctl;
  union {
    uint32_t data;
    struct { uint32_t mux_id; char vchannel_name[IFNAMSIZ]; } mux;
    struct { uint32_t consumer_pipe, producer_pipe; } ep_pair;
    struct { uint32_t unused, agg_size, agg_count; } ingress;
    char pad[20];
  } u;
};
static_assert(sizeof(RmnetExt) == 24, "rmnet_ioctl_extended_s is 24 bytes");

inline bool IpaIoctl(const char *dev, RmnetExt *ext, std::string *error) {
  const int sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (sock < 0) {
    if (error) *error = std::string("socket: ") + strerror(errno);
    return false;
  }
  ifreq ifr{};
  snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", dev);
  ifr.ifr_data = reinterpret_cast<char *>(ext);
  const int rc = ioctl(sock, kRmnetIoctlExtended, &ifr);
  const int saved = errno;
  close(sock);
  if (rc != 0) {
    if (error) *error = std::string("rmnet_ipa ioctl ") + std::to_string(ext->extended_ioctl) + ": " + strerror(saved);
    return false;
  }
  return true;
}

// ---- rtnetlink ---------------------------------------------------------------

class Msg {
 public:
  Msg(uint16_t type, uint16_t flags, const void *body, size_t body_len) {
    buf_.assign(sizeof(nlmsghdr), 0);
    Header()->nlmsg_type = type;
    Header()->nlmsg_flags = flags;
    Append(body, body_len);
  }
  void Attr(uint16_t type, const void *data, size_t len) {
    const size_t at = buf_.size();
    buf_.resize(at + NLA_HDRLEN, 0);
    nlattr *a = reinterpret_cast<nlattr *>(&buf_[at]);
    a->nla_type = type;
    a->nla_len = static_cast<uint16_t>(NLA_HDRLEN + len);
    Append(data, len);
  }
  void U16(uint16_t type, uint16_t v) { Attr(type, &v, sizeof(v)); }
  void U32(uint16_t type, uint32_t v) { Attr(type, &v, sizeof(v)); }
  void Str(uint16_t type, const std::string &s) { Attr(type, s.c_str(), s.size() + 1); }
  size_t Open(uint16_t type) {
    const size_t at = buf_.size();
    Attr(type, nullptr, 0);
    return at;
  }
  void Close(size_t at) {
    reinterpret_cast<nlattr *>(&buf_[at])->nla_len = static_cast<uint16_t>(buf_.size() - at);
  }
  std::vector<uint8_t> &Finish() {
    Header()->nlmsg_len = static_cast<uint32_t>(buf_.size());
    return buf_;
  }
 private:
  nlmsghdr *Header() { return reinterpret_cast<nlmsghdr *>(buf_.data()); }
  void Append(const void *data, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    if (len) buf_.insert(buf_.end(), p, p + len);
    while (buf_.size() % NLA_ALIGNTO) buf_.push_back(0);
  }
  std::vector<uint8_t> buf_;
};

class Netlink {
 public:
  Netlink() : fd_(socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE)) {}
  ~Netlink() { if (fd_ >= 0) close(fd_); }
  Netlink(const Netlink &) = delete;
  Netlink &operator=(const Netlink &) = delete;

  // Sends one request and waits for its acknowledgement. `ignore` is an errno
  // that counts as success, for example EEXIST when creating something twice.
  bool Do(Msg &msg, const char *what, std::string *error, int ignore = 0) {
    if (fd_ < 0) {
      if (error) *error = "netlink socket: " + std::string(strerror(errno));
      return false;
    }
    std::vector<uint8_t> &buf = msg.Finish();
    nlmsghdr *h = reinterpret_cast<nlmsghdr *>(buf.data());
    h->nlmsg_seq = ++seq_;
    if (send(fd_, buf.data(), buf.size(), 0) != static_cast<ssize_t>(buf.size())) {
      if (error) *error = std::string(what) + ": send: " + strerror(errno);
      return false;
    }
    uint8_t reply[4096];
    for (;;) {
      const ssize_t n = recv(fd_, reply, sizeof(reply), 0);
      if (n < 0) {
        if (errno == EINTR) continue;
        if (error) *error = std::string(what) + ": " + strerror(errno);
        return false;
      }
      size_t left = static_cast<size_t>(n);
      const uint8_t *at = reply;
      while (left >= sizeof(nlmsghdr)) {
        const nlmsghdr *r = reinterpret_cast<const nlmsghdr *>(at);
        if (r->nlmsg_len < sizeof(nlmsghdr) || r->nlmsg_len > left) break;
        if (r->nlmsg_seq == seq_ && r->nlmsg_type == NLMSG_ERROR &&
            r->nlmsg_len >= sizeof(nlmsghdr) + sizeof(nlmsgerr)) {
          nlmsgerr e;
          memcpy(&e, at + sizeof(nlmsghdr), sizeof(e));
          const int err = -e.error;
          if (err == 0 || err == ignore) return true;
          if (error) *error = std::string(what) + ": " + strerror(err);
          return false;
        }
        const size_t step = (r->nlmsg_len + 3u) & ~3u;
        if (step >= left) break;
        left -= step;
        at += step;
      }
    }
  }
 private:
  int fd_;
  uint32_t seq_ = 0;
};

inline int LinkIndex(const std::string &name) { return static_cast<int>(if_nametoindex(name.c_str())); }

// ip link add link <real> name <name> type rmnet mux_id <mux> ...
inline bool CreateRmnet(Netlink &nl, const std::string &name, int real_index, uint16_t mux,
                        uint32_t flags, uint32_t mask, std::string *error) {
  ifinfomsg ifi{};
  Msg m(RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL, &ifi, sizeof(ifi));
  m.Str(IFLA_IFNAME, name);
  m.U32(IFLA_LINK, static_cast<uint32_t>(real_index));
  const size_t info = m.Open(IFLA_LINKINFO);
  m.Str(IFLA_INFO_KIND, "rmnet");
  const size_t data = m.Open(IFLA_INFO_DATA);
  m.U16(IFLA_RMNET_MUX_ID, mux);
  ifla_rmnet_flags f{flags, mask};
  m.Attr(IFLA_RMNET_FLAGS, &f, sizeof(f));
  m.Close(data);
  m.Close(info);
  return nl.Do(m, "create rmnet link", error, EEXIST);
}

inline bool DeleteLink(Netlink &nl, int index, std::string *error) {
  ifinfomsg ifi{};
  ifi.ifi_index = index;
  Msg m(RTM_DELLINK, NLM_F_REQUEST | NLM_F_ACK, &ifi, sizeof(ifi));
  return nl.Do(m, "delete link", error, ENODEV);
}

inline bool SetLink(Netlink &nl, int index, bool up, int mtu, std::string *error) {
  ifinfomsg ifi{};
  ifi.ifi_index = index;
  ifi.ifi_change = IFF_UP;
  ifi.ifi_flags = up ? IFF_UP : 0;
  Msg m(RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, &ifi, sizeof(ifi));
  if (mtu > 0) m.U32(IFLA_MTU, static_cast<uint32_t>(mtu));
  return nl.Do(m, up ? "bring the link up" : "bring the link down", error);
}

// Addresses are in network byte order.
inline bool AddAddress4(Netlink &nl, int index, uint32_t address, int prefix, std::string *error) {
  ifaddrmsg a{};
  a.ifa_family = AF_INET;
  a.ifa_prefixlen = static_cast<uint8_t>(prefix);
  a.ifa_scope = RT_SCOPE_UNIVERSE;
  a.ifa_index = static_cast<uint32_t>(index);
  Msg m(RTM_NEWADDR, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE, &a, sizeof(a));
  m.Attr(IFA_LOCAL, &address, sizeof(address));
  m.Attr(IFA_ADDRESS, &address, sizeof(address));
  return nl.Do(m, "add address", error);
}

inline bool FlushAddresses4(Netlink &nl, int index, uint32_t address, int prefix) {
  ifaddrmsg a{};
  a.ifa_family = AF_INET;
  a.ifa_prefixlen = static_cast<uint8_t>(prefix);
  a.ifa_index = static_cast<uint32_t>(index);
  Msg m(RTM_DELADDR, NLM_F_REQUEST | NLM_F_ACK, &a, sizeof(a));
  m.Attr(IFA_LOCAL, &address, sizeof(address));
  return nl.Do(m, "delete address", nullptr, EADDRNOTAVAIL);
}

inline bool DefaultRoute4(Netlink &nl, bool add, int index, uint32_t gateway, uint32_t metric,
                          std::string *error) {
  rtmsg r{};
  r.rtm_family = AF_INET;
  r.rtm_table = RT_TABLE_MAIN;
  // a delete matches a route of any protocol, so one that Wi-Fi's client added goes too
  r.rtm_protocol = add ? RTPROT_STATIC : RTPROT_UNSPEC;
  r.rtm_scope = gateway ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK;
  r.rtm_type = RTN_UNICAST;
  Msg m(add ? RTM_NEWROUTE : RTM_DELROUTE,
        NLM_F_REQUEST | NLM_F_ACK | (add ? (NLM_F_CREATE | NLM_F_REPLACE) : 0), &r, sizeof(r));
  m.U32(RTA_OIF, static_cast<uint32_t>(index));
  if (gateway) m.Attr(RTA_GATEWAY, &gateway, sizeof(gateway));
  m.U32(RTA_PRIORITY, metric);
  return nl.Do(m, add ? "add default route" : "delete default route", error, add ? 0 : ESRCH);
}

inline int PrefixLength(uint32_t mask_host_order) {
  int n = 0;
  while (mask_host_order & 0x80000000u) {
    n++;
    mask_host_order <<= 1;
  }
  return n;
}

}  // namespace aera::net
