/*
 * Copyright (C) 2026 AERA Recovery Project contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * The AP side of the mobile data path: the IPA pipes behind rmnet_ipa0, the
 * rmnet link that carries one mux channel, and the texts for a refused call.
 */
#pragma once

#include <stdio.h>

#include <fstream>
#include <string>

#include "netcfg.h"
#include "qmi_services.h"

namespace aera::cell {

constexpr const char *kRealDev = "rmnet_ipa0";
constexpr const char *kLinkName = "rmnet_data0";
constexpr uint16_t kMux = 1;
// Flag word of the rmnet link: de-aggregation, coalescing, QMAP v5 checksum in
// both directions, and the vendor's flow-control marker bits.
constexpr uint32_t kRmnetFlags = 0xbc000071u;
// Which rmnet_ipa0 the pipe formats were applied to. The IPA driver removes
// that device when the modem stops and registers a new one when it starts, so
// the number changes whenever the formats have to be applied again.
constexpr const char *kFormatMarker = "/tmp/aera-cellular/ipa-formats";

struct IpaPipes {
  uint32_t epid = 0, consumer = 0, producer = 0;
};

// The endpoint id and the pipe pair of rmnet_ipa0, which the modem is told.
inline bool QueryIpa(IpaPipes *out, std::string *error) {
  if (access("/sys/class/net/rmnet_ipa0", F_OK) != 0) {
    qmi::SetError(error, "rmnet_ipa0 is missing");
    return false;
  }
  net::RmnetExt ext{};
  ext.extended_ioctl = net::kExtGetEpid;
  if (!net::IpaIoctl(kRealDev, &ext, error)) return false;
  out->epid = ext.u.data;
  ext = {};
  ext.extended_ioctl = net::kExtGetEpPair;
  if (!net::IpaIoctl(kRealDev, &ext, error)) return false;
  out->consumer = ext.u.ep_pair.consumer_pipe;
  out->producer = ext.u.ep_pair.producer_pipe;
  return true;
}

// The rmnet link on top of rmnet_ipa0. It may exist from an earlier session.
inline bool EnsureLink(net::Netlink &nl, int *link, std::string *error) {
  const int real = net::LinkIndex(kRealDev);
  if (real <= 0) {
    qmi::SetError(error, "rmnet_ipa0 is missing");
    return false;
  }
  if (!net::CreateRmnet(nl, kLinkName, real, kMux, kRmnetFlags, 0xffffffffu, error)) return false;
  *link = net::LinkIndex(kLinkName);
  if (*link <= 0) {
    qmi::SetError(error, "rmnet link did not appear");
    return false;
  }
  return true;
}

// Configures the IPA pipes and registers the mux channel. Runs after the data
// call is up and the link has its address, the order the Android netmgr and the
// other AERA device trees use. Uplink: MAP, aggregation, muxing, checksum
// offload. Downlink: MAP, de-aggregation, demuxing, checksum offload and
// 16 KiB x 32 packet aggregation, which also turns the per-packet IPA status
// header off (a downlink pipe that keeps it crashes the kernel).
inline bool ApplyIpaFormats(std::string *error) {
  const std::string marker = std::string(kRealDev) + " " + std::to_string(net::LinkIndex(kRealDev));
  std::string saved;
  if (std::ifstream f(kFormatMarker); f) std::getline(f, saved);
  const bool done = saved == marker;  // the driver refuses to create the pipes twice
  std::string e;
  net::RmnetExt ext{};
  ext.extended_ioctl = net::kExtSetEgressFormat;
  ext.u.data = net::kEgressMap | net::kEgressAggregation | net::kEgressMuxing | net::kEgressChecksum;
  if (!net::IpaIoctl(kRealDev, &ext, &e) && !done) {
    qmi::SetError(error, "uplink format: %s", e.c_str());
    return false;
  }
  ext = {};
  ext.extended_ioctl = net::kExtSetIngressFormat;
  ext.u.data = net::kIngressMap | net::kIngressDeaggregation | net::kIngressDemuxing | net::kIngressChecksum |
               net::kIngressAggData;
  ext.u.ingress.agg_size = 16384;
  ext.u.ingress.agg_count = 32;
  if (!net::IpaIoctl(kRealDev, &ext, &e) && !done) {
    qmi::SetError(error, "downlink format: %s", e.c_str());
    return false;
  }
  if (!done) {
    std::ofstream f(kFormatMarker, std::ios::trunc);
    f << marker << "\n";
  }
  ext = {};
  ext.extended_ioctl = net::kExtAddMuxChannel;
  ext.u.mux.mux_id = kMux;
  snprintf(ext.u.mux.vchannel_name, sizeof(ext.u.mux.vchannel_name), "%s", kLinkName);
  return net::IpaIoctl(kRealDev, &ext, error);
}

// The network's verbose reason for refusing a data call. Type 6 carries the
// 3GPP cause numbers (TS 24.008, session management).
inline std::string CallFailureText(uint16_t type, uint16_t reason) {
  if (type == 6) {
    switch (reason) {
      case 8: return "The operator has barred this connection";
      case 26: return "The network is out of resources, try again later";
      case 27: return "The network does not know this APN. Check the APN setting";
      case 28: return "The network does not support this address type";
      case 29: return "The network refused the login for this APN";
      case 30: case 31: return "The network refused the data connection";
      case 32: return "The data service is not supported on this plan";
      case 33: return "This SIM has no subscription for that APN";
      case 34: return "The data service is out of order, try again later";
      case 38: return "The network failed, try again later";
      default: break;
    }
  }
  char text[96];
  snprintf(text, sizeof(text), "The network refused the data connection (%u/%u)", type, reason);
  return text;
}

}  // namespace aera::cell
