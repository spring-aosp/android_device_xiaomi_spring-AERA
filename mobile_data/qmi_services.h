/*
 * Copyright (C) 2026 AERA Recovery Project contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Typed calls for the QMI services the cellular provider needs. Layouts follow
 * the QMI service definitions that libqmi and the Qualcomm IDL files publish.
 */
#pragma once

#include <string>
#include <vector>

#include "qmi.h"

namespace aera::qmi {

// ---- DMS: device management -------------------------------------------------

enum DmsMode : uint8_t {
  kModeOnline = 0, kModeLowPower = 1, kModeFactory = 2, kModeOffline = 3,
  kModeReset = 4, kModeShutdown = 5, kModePersistentLowPower = 6,
};

inline const char *DmsModeName(uint8_t mode) {
  static const char *const names[] = {"online", "low power", "factory test", "offline",
                                      "resetting", "shutting down", "persistent low power"};
  return mode < sizeof(names) / sizeof(names[0]) ? names[mode] : "unknown";
}

inline bool DmsGetOperatingMode(Client &c, uint8_t *mode, std::string *error) {
  Message m;
  if (!c.Ask(Request(0x002D), &m, 3000, error)) return false;
  const Tlv *t = m.Find(0x01);
  if (!t || t->value.size() < 1) {
    SetError(error, "no operating mode in the answer");
    return false;
  }
  *mode = t->value[0];
  return true;
}

inline bool DmsSetOperatingMode(Client &c, uint8_t mode, std::string *error) {
  Message m;
  return c.Ask(Request(0x002E).U8(0x01, mode), &m, 10000, error);
}

// ---- UIM: SIM cards ---------------------------------------------------------

enum UimAppState : uint8_t {
  kAppUnknown = 0, kAppDetected = 1, kAppPinRequired = 2, kAppPukRequired = 3,
  kAppPersoCheck = 4, kAppPinBlocked = 5, kAppIllegal = 6, kAppReady = 7,
};

struct UimApp {
  uint8_t type = 0;  // 1 SIM, 2 USIM, 3 RUIM, 4 CSIM, 5 ISIM
  uint8_t state = 0;
  uint8_t pin1_state = 0;  // 1 enabled and not verified, 2 verified, 3 disabled, 4 blocked
  uint8_t pin1_retries = 0, puk1_retries = 0;
  std::vector<uint8_t> aid;
};

struct UimSlot {
  uint8_t card_state = 0;  // 0 absent, 1 present, 2 error
  uint8_t error = 0;
  std::vector<UimApp> apps;
};

struct UimStatus {
  int primary_slot = -1, primary_app = -1;      // the primary 3GPP provisioning session
  int secondary_slot = -1, secondary_app = -1;  // the secondary one
  std::vector<UimSlot> slots;
};

inline const char *UimCardStateName(uint8_t s) {
  return s == 0 ? "absent" : s == 1 ? "present" : "error";
}
inline const char *UimAppTypeName(uint8_t t) {
  static const char *const names[] = {"unknown", "SIM", "USIM", "RUIM", "CSIM", "ISIM"};
  return t < sizeof(names) / sizeof(names[0]) ? names[t] : "unknown";
}
inline const char *UimAppStateName(uint8_t s) {
  static const char *const names[] = {"unknown", "detected", "PIN required", "PUK required",
                                      "check perso", "PIN blocked", "illegal", "ready"};
  return s < sizeof(names) / sizeof(names[0]) ? names[s] : "unknown";
}

inline bool UimGetCardStatus(Client &c, UimStatus *out, std::string *error) {
  Message m;
  if (!c.Ask(Request(0x002F), &m, 5000, error)) return false;
  const Tlv *t = m.Find(0x10);
  if (!t) {
    SetError(error, "no card status in the answer");
    return false;
  }
  Reader r(t->value);
  *out = UimStatus();
  const uint16_t gw_pri = r.U16();
  r.U16();  // 1x primary
  const uint16_t gw_sec = r.U16();
  r.U16();  // 1x secondary
  if (gw_pri != 0xffff) {
    out->primary_slot = gw_pri >> 8;
    out->primary_app = gw_pri & 0xff;
  }
  if (gw_sec != 0xffff) {
    out->secondary_slot = gw_sec >> 8;
    out->secondary_app = gw_sec & 0xff;
  }
  const uint8_t slots = r.U8();
  for (uint8_t s = 0; s < slots && r.ok(); s++) {
    UimSlot slot;
    slot.card_state = r.U8();
    r.U8();  // universal PIN state
    r.U8();  // universal PIN retries
    r.U8();  // universal PUK retries
    slot.error = r.U8();
    const uint8_t apps = r.U8();
    for (uint8_t a = 0; a < apps && r.ok(); a++) {
      UimApp app;
      app.type = r.U8();
      app.state = r.U8();
      r.U8();  // perso state
      r.U8();  // perso feature
      r.U8();  // perso retries
      r.U8();  // perso unblock retries
      app.aid = r.Bytes(r.U8());
      r.U8();  // universal PIN replaces PIN1
      app.pin1_state = r.U8();
      app.pin1_retries = r.U8();
      app.puk1_retries = r.U8();
      r.U8();  // PIN2 state
      r.U8();  // PIN2 retries
      r.U8();  // PUK2 retries
      slot.apps.push_back(std::move(app));
    }
    out->slots.push_back(std::move(slot));
  }
  if (!r.ok()) {
    SetError(error, "card status is cut short");
    return false;
  }
  return true;
}

// Reads the card's ICCID (EF_ICCID under the master file). It can be read while
// the SIM is still PIN locked. session_type 6 is "card on slot 1", 7 slot 2.
inline bool UimReadIccid(Client &c, uint8_t session_type, std::vector<uint8_t> *out, std::string *error) {
  Request req(0x0020);
  req.Add(0x01, Buf().U8(session_type).U8(0));
  req.Add(0x02, Buf().U16(0x2FE2).U8(2).U8(0x00).U8(0x3F));  // file 2FE2, path 3F00
  req.Add(0x03, Buf().U16(0).U16(0));                        // the whole file
  Message m;
  if (!c.Ask(req, &m, 5000, error)) return false;
  const Tlv *t = m.Find(0x11);
  if (!t) {
    SetError(error, "no file content in the answer");
    return false;
  }
  Reader r(t->value);
  const uint16_t n = r.U16();
  *out = r.Bytes(n);
  if (!r.ok() || out->empty()) {
    SetError(error, "ICCID is empty");
    return false;
  }
  return true;
}

// Verifies PIN1 of one card application. A wrong PIN costs one of the retries
// left, so only call this with a PIN the user typed or saved for this card.
// session_type 6 is "card on slot 1", 7 is "card on slot 2".
enum class PinOutcome { kAccepted, kRejected, kNoAnswer };

inline PinOutcome UimVerifyPin(Client &c, uint8_t session_type, const std::vector<uint8_t> &aid,
                               const std::string &pin, uint8_t *verify_left, uint8_t *unblock_left,
                               std::string *error) {
  Buf session;
  session.U8(session_type).U8(static_cast<uint8_t>(aid.size())).Bytes(aid.data(), aid.size());
  Buf info;
  info.U8(1).U8(static_cast<uint8_t>(pin.size())).Bytes(pin.data(), pin.size());
  Request req(0x0026);
  req.Add(0x01, session).Add(0x02, info);
  Message m;
  const bool sent = c.Call(req, &m, 8000, error);
  // The PIN sits in the request and in the field buffer. Overwrite both.
  req.Wipe();
  info.Wipe();
  if (!sent) return PinOutcome::kNoAnswer;
  if (const Tlv *t = m.Find(0x10)) {
    Reader r(t->value);
    const uint8_t left = r.U8();
    const uint8_t unblock = r.U8();
    if (r.ok()) {
      if (verify_left) *verify_left = left;
      if (unblock_left) *unblock_left = unblock;
    }
  }
  if (!m.Ok()) {
    SetError(error, "PIN not accepted (QMI error %u)", m.error);
    return PinOutcome::kRejected;
  }
  return PinOutcome::kAccepted;
}

// Hands a card application that no subscription uses yet to a provisioning
// session, so the modem registers with it. session 0 is the primary 3GPP
// session and 2 the secondary one. The slot is 1-based. Ask once per card:
// never repeat it while the modem is still working on the first request.
inline bool UimActivateApp(Client &c, uint8_t session, uint8_t slot, const std::vector<uint8_t> &aid,
                           std::string *error) {
  Request req(0x0038);
  req.Add(0x01, Buf().U8(session).U8(1));
  req.Add(0x10, Buf().U8(slot).U8(static_cast<uint8_t>(aid.size())).Bytes(aid.data(), aid.size()));
  Message m;
  return c.Ask(req, &m, 10000, error);
}

// ---- NAS: network registration and signal -----------------------------------

struct NasServing {
  uint8_t registration = 4;  // 0 none, 1 registered, 2 searching, 3 denied, 4 unknown
  uint8_t cs_attach = 0, ps_attach = 0;  // 1 attached
  std::vector<uint8_t> radios;           // 4 GSM, 5 UMTS, 8 LTE, 12 NR5G
  uint16_t mcc = 0, mnc = 0;
  std::string operator_name;
  bool roaming = false;
};

inline bool NasGetServingSystem(Client &c, NasServing *out, std::string *error) {
  Message m;
  if (!c.Ask(Request(0x0024), &m, 4000, error)) return false;
  const Tlv *t = m.Find(0x01);
  if (!t) {
    SetError(error, "no serving system in the answer");
    return false;
  }
  *out = NasServing();
  Reader r(t->value);
  out->registration = r.U8();
  out->cs_attach = r.U8();
  out->ps_attach = r.U8();
  r.U8();  // selected network: 1 3GPP2, 2 3GPP
  const uint8_t radios = r.U8();
  for (uint8_t i = 0; i < radios && r.ok(); i++) out->radios.push_back(r.U8());
  if (!r.ok()) {
    SetError(error, "serving system is cut short");
    return false;
  }
  if (const Tlv *plmn = m.Find(0x12)) {
    Reader p(plmn->value);
    out->mcc = p.U16();
    out->mnc = p.U16();
    const uint8_t len = p.U8();
    const std::vector<uint8_t> name = p.Bytes(len);
    if (p.ok()) out->operator_name.assign(name.begin(), name.end());
  }
  if (const Tlv *roam = m.Find(0x10)) out->roaming = !roam->value.empty() && roam->value[0] != 0 && roam->value[0] != 1;
  return true;
}

inline const char *NasRadioName(uint8_t radio) {
  switch (radio) {
    case 4: return "2G";
    case 5: return "3G";
    case 8: return "4G";
    case 12: return "5G";
    default: return "";
  }
}

struct NasSignal {
  bool valid = false;
  int dbm = 0;          // RSRP for 4G and 5G, RSSI for 2G and 3G
  uint8_t radio = 0;    // same codes as NasServing::radios
};

// Signal of the strongest technology that reports one. Newer modems answer
// through "signal info", which also has 5G. Older ones only have the single
// "signal strength" value.
inline bool NasGetSignal(Client &c, NasSignal *out, std::string *error) {
  *out = NasSignal();
  Message m;
  if (c.Ask(Request(0x004F), &m, 4000, nullptr)) {
    if (const Tlv *nr = m.Find(0x17)) {
      Reader r(nr->value);
      const int16_t rsrp = r.S16();
      if (r.ok() && rsrp != 0 && rsrp != -32768) {
        *out = NasSignal{true, rsrp, 12};
        return true;
      }
    }
    if (const Tlv *lte = m.Find(0x14)) {
      Reader r(lte->value);
      r.S8();
      r.S8();
      const int16_t rsrp = r.S16();
      if (r.ok() && rsrp != 0 && rsrp != -32768) {
        *out = NasSignal{true, rsrp, 8};
        return true;
      }
    }
    if (const Tlv *wcdma = m.Find(0x13)) {
      Reader r(wcdma->value);
      const int8_t rssi = r.S8();
      if (r.ok() && rssi != 0) {
        *out = NasSignal{true, rssi, 5};
        return true;
      }
    }
    if (const Tlv *gsm = m.Find(0x12)) {
      Reader r(gsm->value);
      const int8_t rssi = r.S8();
      if (r.ok() && rssi != 0) {
        *out = NasSignal{true, rssi, 4};
        return true;
      }
    }
  }
  if (!c.Ask(Request(0x0020), &m, 4000, error)) return false;
  const Tlv *t = m.Find(0x01);
  if (!t) {
    SetError(error, "no signal strength in the answer");
    return false;
  }
  Reader r(t->value);
  const int8_t dbm = r.S8();
  const uint8_t radio = r.U8();
  if (r.ok() && dbm != 0) *out = NasSignal{true, dbm, radio};
  return true;
}

// 0 to 4 bars. Thresholds follow what Android uses for each technology.
inline int SignalBars(const NasSignal &s) {
  if (!s.valid) return -1;
  if (s.radio == 8 || s.radio == 12) {
    return s.dbm >= -85 ? 4 : s.dbm >= -95 ? 3 : s.dbm >= -105 ? 2 : s.dbm >= -115 ? 1 : 0;
  }
  return s.dbm >= -70 ? 4 : s.dbm >= -85 ? 3 : s.dbm >= -100 ? 2 : s.dbm >= -110 ? 1 : 0;
}

// Points the NAS client at one subscription (0 primary, 1 secondary).
inline bool NasBindSubscription(Client &c, uint8_t subscription, std::string *error) {
  Message m;
  return c.Ask(Request(0x0045).U8(0x01, subscription), &m, 3000, error);
}

// ---- DPM: the modem is told which IPA pipes carry its data -------------------

// Registers the AP's hardware accelerated data port with the modem. Without
// it the modem answers every WDA and WDS data request with an error, so it has
// to come after the IPA pipes exist (rmnet_ipa format ioctls) and before WDA.
// The pipe numbers are the ones RMNET_IOCTL_GET_EP_PAIR reports.
inline bool DpmOpenPort(Client &c, uint32_t ep_type, uint32_t ep_iface, uint32_t consumer_pipe,
                        uint32_t producer_pipe, std::string *error) {
  Request req(0x0020);
  req.Add(0x11, Buf().U8(1).U32(ep_type).U32(ep_iface).U32(consumer_pipe).U32(producer_pipe));
  Message m;
  return c.Ask(req, &m, 5000, error);
}

// ---- WDA: data format on the modem side -------------------------------------

// Endpoint of the IPA data pipe: embedded (4), interface 1. The same number
// rmnet_ipa reports through RMNET_IOCTL_GET_EPID.
constexpr uint32_t kEndpointEmbedded = 4;

struct WdaFormat {
  uint32_t link_layer = 2;         // 1 Ethernet, 2 raw IP
  uint32_t ul_protocol = 9;        // 0 none, 5 QMAP, 9 QMAP with checksum offload (v5)
  uint32_t dl_protocol = 9;
  uint32_t dl_max_datagrams = 32;
  uint32_t dl_max_size = 16384;
  uint32_t ul_max_datagrams = 32;  // 0 leaves the uplink limits out
  uint32_t ul_max_size = 16384;
  uint32_t endpoint_type = kEndpointEmbedded;
  uint32_t endpoint_iface = 1;
};

inline bool WdaSetDataFormat(Client &c, const WdaFormat &f, WdaFormat *applied, std::string *error) {
  Request req(0x0020);
  req.U8(0x10, 0);  // no QoS header
  req.U32(0x11, f.link_layer);
  req.U32(0x12, f.ul_protocol);
  req.U32(0x13, f.dl_protocol);
  req.U32(0x15, f.dl_max_datagrams);
  req.U32(0x16, f.dl_max_size);
  req.Add(0x17, Buf().U32(f.endpoint_type).U32(f.endpoint_iface));
  if (f.ul_max_datagrams) req.U32(0x1B, f.ul_max_datagrams);
  if (f.ul_max_size) req.U32(0x1C, f.ul_max_size);
  Message m;
  if (!c.Ask(req, &m, 5000, error)) return false;
  if (applied) {
    *applied = f;
    // what the modem did not repeat counts as not accepted
    applied->link_layer = applied->ul_protocol = applied->dl_protocol = 0;
    applied->dl_max_datagrams = 0;
    applied->dl_max_size = 0;
    auto u32 = [&](uint8_t type, uint32_t *to) {
      if (const Tlv *t = m.Find(type)) {
        Reader r(t->value);
        const uint32_t v = r.U32();
        if (r.ok()) *to = v;
      }
    };
    u32(0x11, &applied->link_layer);
    u32(0x12, &applied->ul_protocol);
    u32(0x13, &applied->dl_protocol);
    u32(0x15, &applied->dl_max_datagrams);
    u32(0x16, &applied->dl_max_size);
  }
  return true;
}

// ---- WDS: the data call ------------------------------------------------------

inline bool WdsBindSubscription(Client &c, uint32_t subscription, std::string *error) {
  Message m;
  return c.Ask(Request(0x00AF).U32(0x01, subscription), &m, 3000, error);
}

// The subscription the WDS client is bound to (1 primary, 2 secondary).
inline bool WdsGetBoundSubscription(Client &c, uint32_t *subscription, std::string *error) {
  Message m;
  if (!c.Ask(Request(0x00B0), &m, 3000, error)) return false;
  const Tlv *t = m.Find(0x10);
  if (t) {
    Reader r(t->value);
    const uint32_t v = r.U32();
    if (r.ok()) {
      *subscription = v;
      return true;
    }
  }
  SetError(error, "no subscription in the answer");
  return false;
}

inline bool WdsBindMuxDataPort(Client &c, uint32_t ep_type, uint32_t ep_iface, uint8_t mux_id,
                               std::string *error) {
  Request req(0x00A2);
  req.Add(0x10, Buf().U32(ep_type).U32(ep_iface));
  req.U8(0x11, mux_id);
  Message m;
  return c.Ask(req, &m, 3000, error);
}

// QMI_WDS_SET_IP_FAMILY: the family the next start network request uses.
inline bool WdsSetIpFamily(Client &c, uint8_t family, std::string *error) {
  Message m;
  return c.Ask(Request(0x004D).U8(0x01, family), &m, 3000, error);
}

struct WdsStart {
  uint32_t handle = 0;
  uint16_t end_type = 0, end_reason = 0;  // verbose call end reason when it fails
};

// ip_family: 4 for IPv4 only, 6 for IPv6 only, 8 for either.
inline bool WdsStartNetwork(Client &c, const std::string &apn, uint8_t ip_family, WdsStart *out,
                            std::string *error) {
  Request req(0x0020);
  if (!apn.empty()) req.Raw(0x14, apn.data(), apn.size());
  req.U8(0x19, ip_family);
  Message m;
  if (!c.Call(req, &m, 75000, error)) return false;
  *out = WdsStart();
  if (const Tlv *t = m.Find(0x11)) {
    Reader r(t->value);
    out->end_type = r.U16();
    out->end_reason = r.U16();
  }
  if (!m.Ok()) {
    SetError(error, "start network refused (QMI error %u, reason %u/%u)", m.error, out->end_type,
             out->end_reason);
    return false;
  }
  const Tlv *h = m.Find(0x01);
  if (!h) {
    SetError(error, "no packet data handle in the answer");
    return false;
  }
  Reader r(h->value);
  out->handle = r.U32();
  if (!r.ok()) {
    SetError(error, "no packet data handle in the answer");
    return false;
  }
  return true;
}

inline bool WdsStopNetwork(Client &c, uint32_t handle, std::string *error) {
  Message m;
  return c.Ask(Request(0x0021).U32(0x01, handle), &m, 15000, error);
}

// 1 disconnected, 2 connected, 3 suspended, 4 authenticating.
inline bool WdsGetPacketStatus(Client &c, uint8_t *status, std::string *error) {
  Message m;
  if (!c.Ask(Request(0x0022), &m, 3000, error)) return false;
  const Tlv *t = m.Find(0x01);
  if (!t || t->value.empty()) {
    SetError(error, "no packet status in the answer");
    return false;
  }
  *status = t->value[0];
  return true;
}

// IPv4 numbers are in host order (a.b.c.d is a<<24 | b<<16 | c<<8 | d).
struct WdsSettings {
  uint32_t address = 0, mask = 0, gateway = 0, dns1 = 0, dns2 = 0, mtu = 0;
  std::string apn;
};

// Packet counters the modem keeps for the bound data session.
struct WdsStats {
  uint32_t tx_packets = 0, rx_packets = 0, tx_errors = 0, rx_errors = 0, tx_dropped = 0, rx_dropped = 0;
  uint64_t tx_bytes = 0, rx_bytes = 0;
};

inline bool WdsGetPacketStats(Client &c, WdsStats *out, std::string *error) {
  Request req(0x0024);
  req.U32(0x01, 0xFF);
  Message m;
  if (!c.Ask(req, &m, 3000, error)) return false;
  auto u32 = [&](uint8_t type, uint32_t *to) {
    if (const Tlv *t = m.Find(type)) {
      Reader r(t->value);
      const uint32_t v = r.U32();
      if (r.ok()) *to = v;
    }
  };
  auto u64 = [&](uint8_t type, uint64_t *to) {
    if (const Tlv *t = m.Find(type)) {
      Reader r(t->value);
      const uint32_t lo = r.U32(), hi = r.U32();
      if (r.ok()) *to = (static_cast<uint64_t>(hi) << 32) | lo;
    }
  };
  u32(0x10, &out->tx_packets);
  u32(0x11, &out->rx_packets);
  u32(0x12, &out->tx_errors);
  u32(0x13, &out->rx_errors);
  u32(0x14, &out->tx_dropped);
  u32(0x15, &out->rx_dropped);
  u64(0x19, &out->tx_bytes);
  u64(0x1A, &out->rx_bytes);
  return true;
}

inline bool WdsGetSettings(Client &c, WdsSettings *out, std::string *error) {
  // APN name, DNS, IP address, gateway info, MTU
  Request req(0x002D);
  req.U32(0x10, (1u << 3) | (1u << 4) | (1u << 8) | (1u << 9) | (1u << 13));
  Message m;
  if (!c.Ask(req, &m, 4000, error)) return false;
  *out = WdsSettings();
  auto u32 = [&](uint8_t type, uint32_t *to) {
    if (const Tlv *t = m.Find(type)) {
      Reader r(t->value);
      const uint32_t v = r.U32();
      if (r.ok()) *to = v;
    }
  };
  u32(0x15, &out->dns1);
  u32(0x16, &out->dns2);
  u32(0x1E, &out->address);
  u32(0x20, &out->gateway);
  u32(0x21, &out->mask);
  u32(0x29, &out->mtu);
  if (const Tlv *t = m.Find(0x14)) out->apn.assign(t->value.begin(), t->value.end());
  return true;
}

inline std::string Ipv4Text(uint32_t host_order) {
  char text[20];
  snprintf(text, sizeof(text), "%u.%u.%u.%u", (host_order >> 24) & 0xff, (host_order >> 16) & 0xff,
           (host_order >> 8) & 0xff, host_order & 0xff);
  return text;
}

}  // namespace aera::qmi
