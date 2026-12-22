/*
 * Copyright (C) 2026 AERA Recovery Project contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Minimal QMI client over QRTR. The modem's QMI services are reached through
 * AF_QIPCRTR sockets and found with the kernel name service, so no vendor
 * library is needed. One Client talks to one service.
 *
 * Wire format of a QMI message on QRTR (no QMUX header, no client id):
 *   u8 kind (0 request, 2 response, 4 indication), le16 txn, le16 id,
 *   le16 length, then TLVs: u8 type, le16 length, value.
 */
#pragma once

#include <errno.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

namespace aera::qmi {

enum Service : uint32_t {
  kWds = 1,   // wireless data
  kDms = 2,   // device management
  kNas = 3,   // network access
  kUim = 11,  // SIM
  kWda = 26,  // data administrative
  kDsd = 42,  // data system determination
  kDpm = 47,  // data port mapper
};

enum Kind : uint8_t { kRequest = 0, kResponse = 2, kIndication = 4 };

inline int64_t NowMs() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

inline uint16_t Le16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
inline uint32_t Le32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline void Put16(std::vector<uint8_t> *out, uint16_t v) {
  out->push_back(static_cast<uint8_t>(v & 0xff));
  out->push_back(static_cast<uint8_t>(v >> 8));
}
inline void Put32(std::vector<uint8_t> *out, uint32_t v) {
  for (int i = 0; i < 4; i++) out->push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xff));
}

// memset that the compiler may not drop, for buffers that held a secret.
inline void SecureWipe(void *data, size_t len) {
  volatile uint8_t *p = static_cast<volatile uint8_t *>(data);
  while (len--) *p++ = 0;
}

inline void SetError(std::string *error, const char *fmt, ...) {
  if (!error) return;
  char text[160];
  va_list args;
  va_start(args, fmt);
  vsnprintf(text, sizeof(text), fmt, args);
  va_end(args);
  *error = text;
}

// A field that is several values wide: build it, then add it as one TLV.
class Buf {
 public:
  Buf &U8(uint8_t v) { bytes_.push_back(v); return *this; }
  Buf &U16(uint16_t v) { Put16(&bytes_, v); return *this; }
  Buf &U32(uint32_t v) { Put32(&bytes_, v); return *this; }
  Buf &Bytes(const void *data, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    bytes_.insert(bytes_.end(), p, p + len);
    return *this;
  }
  const std::vector<uint8_t> &bytes() const { return bytes_; }
  // For fields that hold a secret such as a PIN.
  void Wipe() { if (!bytes_.empty()) SecureWipe(bytes_.data(), bytes_.size()); }
 private:
  std::vector<uint8_t> bytes_;
};

class Request {
 public:
  explicit Request(uint16_t id) : id_(id) {}
  Request &Raw(uint8_t type, const void *data, size_t len) {
    tlvs_.push_back(type);
    Put16(&tlvs_, static_cast<uint16_t>(len));
    const uint8_t *p = static_cast<const uint8_t *>(data);
    tlvs_.insert(tlvs_.end(), p, p + len);
    return *this;
  }
  Request &Add(uint8_t type, const Buf &buf) { return Raw(type, buf.bytes().data(), buf.bytes().size()); }
  Request &U8(uint8_t type, uint8_t v) { return Raw(type, &v, 1); }
  Request &U16(uint8_t type, uint16_t v) { return Add(type, Buf().U16(v)); }
  Request &U32(uint8_t type, uint32_t v) { return Add(type, Buf().U32(v)); }
  uint16_t id() const { return id_; }
  const std::vector<uint8_t> &payload() const { return tlvs_; }
  void Wipe() { if (!tlvs_.empty()) SecureWipe(tlvs_.data(), tlvs_.size()); }
 private:
  uint16_t id_;
  std::vector<uint8_t> tlvs_;
};

struct Tlv {
  uint8_t type = 0;
  std::vector<uint8_t> value;
};

// A parsed response or indication.
class Message {
 public:
  uint8_t kind = 0;
  uint16_t txn = 0, id = 0;
  uint16_t result = 0xffff, error = 0;  // from TLV 0x02: result 0 is success
  std::vector<Tlv> tlvs;

  bool Parse(const uint8_t *buf, size_t n) {
    tlvs.clear();
    if (n < 7) return false;
    kind = buf[0];
    txn = Le16(buf + 1);
    id = Le16(buf + 3);
    const size_t length = Le16(buf + 5);
    if (n < 7 + length) return false;
    size_t off = 7;
    const size_t end = 7 + length;
    while (off + 3 <= end) {
      Tlv t;
      t.type = buf[off];
      const size_t len = Le16(buf + off + 1);
      if (off + 3 + len > end) return false;
      t.value.assign(buf + off + 3, buf + off + 3 + len);
      if (t.type == 0x02 && len >= 4) {
        result = Le16(&buf[off + 3]);
        error = Le16(&buf[off + 5]);
      }
      tlvs.push_back(std::move(t));
      off += 3 + len;
    }
    return off == end;
  }
  const Tlv *Find(uint8_t type) const {
    for (const Tlv &t : tlvs) if (t.type == type) return &t;
    return nullptr;
  }
  bool Ok() const { return result == 0; }
};

// Bounds-checked reader for the fields inside one TLV. A read past the end
// sets a flag and returns 0, so a decoder can read straight through and check
// ok() once at the end.
class Reader {
 public:
  explicit Reader(const std::vector<uint8_t> &v) : p_(v.data()), left_(v.size()) {}
  uint8_t U8() { return Take(1) ? p_[-1] : 0; }
  int8_t S8() { return static_cast<int8_t>(U8()); }
  uint16_t U16() { return Take(2) ? Le16(p_ - 2) : 0; }
  int16_t S16() { return static_cast<int16_t>(U16()); }
  uint32_t U32() { return Take(4) ? Le32(p_ - 4) : 0; }
  std::vector<uint8_t> Bytes(size_t n) {
    if (!Take(n)) return {};
    return std::vector<uint8_t>(p_ - n, p_);
  }
  bool ok() const { return ok_; }
  size_t left() const { return left_; }
 private:
  bool Take(size_t n) {
    if (!ok_ || n > left_) { ok_ = false; return false; }
    p_ += n;
    left_ -= n;
    return true;
  }
  const uint8_t *p_;
  size_t left_;
  bool ok_ = true;
};

namespace detail {
inline void Control(uint8_t *pkt, uint32_t cmd, uint32_t service) {
  memset(pkt, 0, 20);
  for (int i = 0; i < 4; i++) {
    pkt[i] = static_cast<uint8_t>((cmd >> (8 * i)) & 0xff);
    pkt[4 + i] = static_cast<uint8_t>((service >> (8 * i)) & 0xff);
  }
}
inline int OpenSocket(sockaddr_qrtr *local) {
  const int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  socklen_t len = sizeof(*local);
  if (getsockname(fd, reinterpret_cast<sockaddr *>(local), &len) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}
// Registers a lookup with the name service. The service list for `service`
// arrives as NEW_SERVER packets, ended by an all-zero one. The registration
// stays, so the name service also announces later arrivals and departures.
inline bool Subscribe(int fd, const sockaddr_qrtr &local, uint32_t service) {
  uint8_t pkt[20];
  Control(pkt, QRTR_TYPE_NEW_LOOKUP, service);
  sockaddr_qrtr ctrl{};
  ctrl.sq_family = AF_QIPCRTR;
  ctrl.sq_node = local.sq_node;
  ctrl.sq_port = QRTR_PORT_CTRL;
  return sendto(fd, pkt, sizeof(pkt), 0, reinterpret_cast<sockaddr *>(&ctrl), sizeof(ctrl)) ==
         static_cast<ssize_t>(sizeof(pkt));
}
}  // namespace detail

class Client {
 public:
  Client() = default;
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;
  ~Client() { Close(); }

  // Waits up to timeout_ms for the service to exist, then opens a socket to it.
  bool Open(uint32_t service, int timeout_ms, std::string *error) {
    Close();
    sockaddr_qrtr local{};
    ns_fd_ = detail::OpenSocket(&local);
    if (ns_fd_ < 0 || !detail::Subscribe(ns_fd_, local, service)) {
      SetError(error, "QRTR is not available: %s", strerror(errno));
      Close();
      return false;
    }
    service_ = service;
    const int64_t deadline = NowMs() + timeout_ms;
    while (port_ == 0) {
      const int64_t left = deadline - NowMs();
      if (left < 0 || !Pump(static_cast<int>(left), nullptr)) break;
    }
    if (port_ == 0) {
      SetError(error, "QMI service %u is not up", service);
      Close();
      return false;
    }
    sockaddr_qrtr unused{};
    fd_ = detail::OpenSocket(&unused);
    if (fd_ < 0) {
      SetError(error, "QRTR socket: %s", strerror(errno));
      Close();
      return false;
    }
    lost_ = false;
    return true;
  }

  void Close() {
    if (fd_ >= 0) close(fd_);
    if (ns_fd_ >= 0) close(ns_fd_);
    fd_ = ns_fd_ = -1;
    node_ = port_ = 0;
    pending_.clear();
  }

  bool is_open() const { return fd_ >= 0; }
  // True once the name service reported the service gone, for example when the
  // modem restarted. The Client has to be opened again.
  bool lost() const { return lost_; }
  int fd() const { return fd_; }
  int ns_fd() const { return ns_fd_; }

  bool Call(const Request &req, Message *resp, int timeout_ms, std::string *error) {
    if (fd_ < 0) {
      SetError(error, "not connected");
      return false;
    }
    Drain();
    uint16_t txn = ++txn_;
    if (txn == 0) txn = ++txn_;
    std::vector<uint8_t> pkt;
    pkt.reserve(7 + req.payload().size());
    pkt.push_back(kRequest);
    Put16(&pkt, txn);
    Put16(&pkt, req.id());
    Put16(&pkt, static_cast<uint16_t>(req.payload().size()));
    pkt.insert(pkt.end(), req.payload().begin(), req.payload().end());
    sockaddr_qrtr to{};
    to.sq_family = AF_QIPCRTR;
    to.sq_node = node_;
    to.sq_port = port_;
    if (sendto(fd_, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr *>(&to), sizeof(to)) !=
        static_cast<ssize_t>(pkt.size())) {
      SetError(error, "send: %s", strerror(errno));
      if (errno == ENETRESET || errno == EHOSTUNREACH || errno == ECONNRESET) lost_ = true;
      return false;
    }
    const int64_t deadline = NowMs() + timeout_ms;
    for (;;) {
      Message m;
      const int64_t left = deadline - NowMs();
      const int rc = Receive(left < 0 ? 0 : static_cast<int>(left), &m);
      if (rc == 0) {
        SetError(error, "no answer from the modem (%d ms)", timeout_ms);
        return false;
      }
      if (rc < 0) {
        SetError(error, "receive: %s", strerror(errno));
        return false;
      }
      if (m.kind == kResponse && m.txn == txn) {
        *resp = std::move(m);
        return true;
      }
      if (m.kind == kIndication) pending_.push_back(std::move(m));
    }
  }

  // Like Call, but turns a QMI error result into an error text.
  bool Ask(const Request &req, Message *resp, int timeout_ms, std::string *error) {
    if (!Call(req, resp, timeout_ms, error)) return false;
    if (!resp->Ok()) {
      SetError(error, "QMI error %u (result %u)", resp->error, resp->result);
      return false;
    }
    return true;
  }

  // The next indication, or false after timeout_ms.
  bool NextIndication(Message *out, int timeout_ms) {
    if (!pending_.empty()) {
      *out = std::move(pending_.front());
      pending_.pop_front();
      return true;
    }
    const int64_t deadline = NowMs() + timeout_ms;
    for (;;) {
      Message m;
      const int64_t left = deadline - NowMs();
      if (Receive(left < 0 ? 0 : static_cast<int>(left), &m) <= 0) return false;
      if (m.kind == kIndication) {
        *out = std::move(m);
        return true;
      }
    }
  }

 private:
  // Reads name service announcements. Returns false on timeout or error.
  bool Pump(int timeout_ms, bool *got) {
    pollfd p{ns_fd_, POLLIN, 0};
    int rc;
    do { rc = poll(&p, 1, timeout_ms); } while (rc < 0 && errno == EINTR);
    if (rc <= 0) return false;
    uint8_t buf[64];
    sockaddr_qrtr from{};
    socklen_t flen = sizeof(from);
    const ssize_t n = recvfrom(ns_fd_, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&from), &flen);
    if (n < 20) return true;
    const uint32_t cmd = Le32(buf);
    const uint32_t service = Le32(buf + 4);
    const uint32_t node = Le32(buf + 12);
    const uint32_t port = Le32(buf + 16);
    if (service != service_ || port == 0) return true;
    if (cmd == QRTR_TYPE_NEW_SERVER && port_ == 0) {
      node_ = node;
      port_ = port;
      if (got) *got = true;
    } else if (cmd == QRTR_TYPE_DEL_SERVER && node == node_ && port == port_) {
      lost_ = true;
    }
    return true;
  }

  void Drain() {
    while (ns_fd_ >= 0) {
      pollfd p{ns_fd_, POLLIN, 0};
      if (poll(&p, 1, 0) <= 0 || !Pump(0, nullptr)) break;
    }
  }

  // 1: a QMI message was read, 0: timeout, -1: error.
  int Receive(int timeout_ms, Message *out) {
    const int64_t deadline = NowMs() + timeout_ms;
    for (;;) {
      pollfd p[2] = {{fd_, POLLIN, 0}, {ns_fd_, POLLIN, 0}};
      const int64_t left = deadline - NowMs();
      int rc;
      do { rc = poll(p, 2, left < 0 ? 0 : static_cast<int>(left)); } while (rc < 0 && errno == EINTR);
      if (rc < 0) return -1;
      if (rc == 0) return 0;
      if (p[1].revents & POLLIN) Pump(0, nullptr);
      if (!(p[0].revents & POLLIN)) continue;
      uint8_t buf[16384];
      sockaddr_qrtr from{};
      socklen_t flen = sizeof(from);
      const ssize_t n = recvfrom(fd_, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&from), &flen);
      if (n < 0) return errno == EAGAIN ? 0 : -1;
      if (from.sq_port == QRTR_PORT_CTRL) continue;
      if (out->Parse(buf, static_cast<size_t>(n))) return 1;
    }
  }

  int fd_ = -1, ns_fd_ = -1;
  uint32_t service_ = 0, node_ = 0, port_ = 0;
  uint16_t txn_ = 0;
  bool lost_ = false;
  std::deque<Message> pending_;
};

}  // namespace aera::qmi
