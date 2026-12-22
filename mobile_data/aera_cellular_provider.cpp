/*
 * Copyright (C) 2026 AERA Recovery Project contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Mobile data provider for Redmi 15 5G / POCO M7 Plus 5G recovery. AERA's UI
 * only consumes a provider; this one talks to the modem over QMI (qmi.h) and
 * sets up the IPA/rmnet data path (netcfg.h), without the vendor RIL.
 *
 * Interface towards AERA (bootable/recovery/aera_mobile/client.hpp):
 *   - SOCK_SEQPACKET socket /dev/socket/aera-cellular. One command per
 *     connection, one reply: "connect {json}", "disconnect",
 *     "disconnect-async", "verify-pin {json}". The reply is "OK" or text.
 *   - /tmp/aera-cellular/status.json, version 1, rewritten when it changes.
 *
 * One worker thread owns every QMI client and all network state. Command
 * threads only record what is wanted and wait for the worker.
 */
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

#include "data_path.h"
#include "json_lite.h"
#include "qmi_services.h"
#include "sha256.h"

namespace {

using namespace aera::qmi;
namespace net = aera::net;
using std::chrono::milliseconds;

constexpr const char *kSocketPath = "/dev/socket/aera-cellular";
constexpr const char *kStateDir = "/tmp/aera-cellular";
constexpr const char *kStatusPath = "/tmp/aera-cellular/status.json";
constexpr const char *kPrepScript = "/system/bin/aera-cell-prep.sh";
constexpr const char *kModemState = "/sys/class/remoteproc/remoteproc2/state";
constexpr const char *kResolver = "/system/etc/resolv.conf";
// AERA holds this lock exclusively while it flashes, restores or wipes.
constexpr const char *kLeasePath = "/tmp/aera-cellular-operation.lock";
// Wi-Fi keeps priority when both are up; cellular stays as the fallback route.
constexpr int kRouteMetric = 30000;

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "aera-cellular", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "aera-cellular", __VA_ARGS__)

std::atomic<bool> g_stop{false};

std::string Trim(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
  return s;
}

std::string ReadFile(const std::string &path) {
  std::ifstream f(path);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

bool WriteFile(const std::string &path, const std::string &data) {
  const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return false;
  size_t done = 0;
  while (done < data.size()) {
    const ssize_t n = write(fd, data.data() + done, data.size() - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    done += static_cast<size_t>(n);
  }
  close(fd);
  return done == data.size();
}

// The browser and stream jails read this file as an unprivileged user, and init
// starts this service with umask 077, so the mode is set explicitly.
bool WriteResolver(const std::string &data) {
  const bool ok = WriteFile(kResolver, data);
  return chmod(kResolver, 0644) == 0 && ok;
}

bool WriteAtomic(const std::string &path, const std::string &data) {
  const std::string tmp = path + ".tmp";
  return WriteFile(tmp, data) && rename(tmp.c_str(), path.c_str()) == 0;
}

bool Wlan0Present() { return access("/sys/class/net/wlan0", F_OK) == 0; }

// True while a Wi-Fi interface carries the IPv4 default route.
bool WifiHasDefaultRoute() {
  std::istringstream in(ReadFile("/proc/net/route"));
  std::string line;
  std::getline(in, line);  // header
  while (std::getline(in, line)) {
    char iface[32];
    unsigned destination = 1, flags = 0;
    if (sscanf(line.c_str(), "%31s %x %*x %x", iface, &destination, &flags) == 3 && destination == 0 &&
        (flags & 1) && strncmp(iface, "wlan", 4) == 0)
      return true;
  }
  return false;
}

// Wi-Fi counts as connected when its carrier is up and it holds the default route.
bool WifiConnected() {
  return Trim(ReadFile("/sys/class/net/wlan0/carrier")) == "1" && WifiHasDefaultRoute();
}

bool ServiceRunning(const char *name) {
  char value[PROP_VALUE_MAX] = {};
  __system_property_get((std::string("init.svc.") + name).c_str(), value);
  return strcmp(value, "running") == 0;
}

// Name of another processor that is running (audio DSP, Wi-Fi), or "". They load
// their firmware from the mount and use the storage helpers the modem uses.
std::string OtherProcessorRunning() {
  for (int i = 0; i < 16; i++) {
    const std::string dir = "/sys/class/remoteproc/remoteproc" + std::to_string(i);
    if (dir + "/state" == kModemState) continue;
    const std::string state = Trim(ReadFile(dir + "/state"));
    if (state == "running") {
      const std::string name = Trim(ReadFile(dir + "/name"));
      return name.empty() ? "a processor" : name;
    }
  }
  return "";
}

bool IsMountPoint(const char *dir) {
  std::istringstream in(ReadFile("/proc/mounts"));
  std::string source, target;
  std::string rest;
  while (in >> source >> target && std::getline(in, rest))
    if (target == dir) return true;
  return false;
}

struct SimInfo {
  int slot = 0, retries = -1;
  std::string id, state;
};

struct Status {
  bool available = true, enabled = false, connected = false, registered = false, signal_valid = false;
  int signal_dbm = 0, bars = -1, subscription = 0;
  std::string state = "off", message = "Mobile data is off", technology, operator_name, address, interface;
  int sim_slot = 0, pin_retries = -1, pin_attempt = 0;
  std::string sim_id, sim_state, pin_request;
  std::string result_outcome, result_id, result_request;
  std::vector<SimInfo> sims;
};

std::string StatusJson(const Status &s, const std::string &boot_id) {
  using aera::json::Escape;
  std::ostringstream o;
  auto text = [&](const char *key, const std::string &v) { o << ",\"" << key << "\":\"" << Escape(v) << "\""; };
  auto flag = [&](const char *key, bool v) { o << ",\"" << key << "\":" << (v ? "true" : "false"); };
  auto num = [&](const char *key, int v) { o << ",\"" << key << "\":" << v; };
  o << "{\"version\":1,\"pid\":" << getpid();
  text("boot_id", boot_id);
  flag("available", s.available);
  flag("enabled", s.enabled);
  flag("connected", s.connected);
  flag("registered", s.registered);
  flag("signal_valid", s.signal_valid);
  num("signal_dbm", s.signal_dbm);
  num("bars", s.bars);
  num("subscription", s.subscription);
  text("state", s.state);
  text("message", s.message);
  text("technology", s.technology);
  text("operator", s.operator_name);
  text("address", s.address);
  text("interface", s.interface);
  num("sim_slot", s.sim_slot);
  text("sim_id", s.sim_id);
  text("sim_state", s.sim_state);
  num("pin_retries", s.pin_retries);
  num("pin_attempt", s.pin_attempt);
  text("pin_request", s.pin_request);
  o << ",\"pin_result\":{\"outcome\":\"" << Escape(s.result_outcome) << "\",\"id\":\"" << Escape(s.result_id)
    << "\",\"request\":\"" << Escape(s.result_request) << "\"},\"sims\":[";
  for (size_t i = 0; i < s.sims.size(); i++) {
    o << (i ? "," : "") << "{\"slot\":" << s.sims[i].slot << ",\"retries\":" << s.sims[i].retries << ",\"id\":\""
      << Escape(s.sims[i].id) << "\",\"state\":\"" << Escape(s.sims[i].state) << "\"}";
  }
  o << "]}\n";
  return o.str();
}

// One SIM slot as the modem reports it.
struct Slot {
  bool present = false;
  std::string state = "absent";  // ready, pin_required, puk_required, blocked, preparing
  int retries = -1;
  std::vector<uint8_t> aid;
  uint8_t app_type = 0, app_state = 0;
};

// What the worker holds while mobile data is on. Only the worker touches it.
struct Session {
  Client dms, nas, uim, dpm, wda, wds;
  bool open = false;       // the QMI clients are open
  bool wda_done = false;   // data port opened and data format set since the modem last started
  bool connected = false;  // a data call is up
  uint32_t handle = 0;
  net::Netlink nl;
  int link = 0;
  uint32_t address = 0;
  int prefix = 0;
  bool resolver_set = false;
  std::string resolver_ours, resolver_before;
  int slot = -1;           // chosen SIM slot, 0-based
  int subscription = 1;    // the modem subscription that card is on, 1 primary or 2 secondary
  WdsSettings settings;    // what the network assigned
  std::vector<uint8_t> aid;
  int down_checks = 0;     // consecutive polls that saw the call dropped
  int retries = 0;
  std::map<int, std::string> sim_ids;  // slot -> id, read once per card
};

class Provider {
 public:
  void Run();

 private:
  // ---- commands, from any thread ----
  std::string Handle(const std::string &command);
  std::string Connect(const std::string &body);
  std::string Disconnect(bool wait);
  std::string VerifyPin(const std::string &body);

  // ---- worker ----
  void Worker();
  bool BringUp(Session &s, uint64_t gen);
  bool PrepareStack(uint64_t gen);
  bool OpenClients(Session &s, uint64_t gen);
  bool ReadSlots(Session &s, std::vector<Slot> *slots, UimStatus *status);
  bool UnlockSim(Session &s, uint64_t gen);
  bool BindSubscription(Session &s);
  bool WaitRegistered(Session &s, uint64_t gen);
  bool ConnectData(Session &s);
  void Monitor(Session &s, uint64_t gen);
  void Refresh(Session &s);
  void TearDown(Session &s);
  bool StopModem(std::string *error);
  bool ReleaseModemStorage(std::string *error);
  bool AcquireLease();  // mu_ held
  void ReleaseLease();  // mu_ held
  void UpdateNetwork(Session &s);
  void RemoveStaleWifiRoutes(Session &s);
  void ApplyResolver(Session &s);
  void RestoreResolver(Session &s);

  // ---- shared state ----
  bool Alive(uint64_t gen);
  bool Pause(uint64_t gen, int ms);
  void SetState(const std::string &state, const std::string &message);
  void Fail(const std::string &message);
  void Publish();  // call with mu_ held
  std::string NewToken();

  std::mutex mu_;
  std::condition_variable cv_;
  Status st_;
  bool want_ = false;
  std::string want_apn_;
  int want_sub_ = 0;
  uint64_t want_gen_ = 0;
  bool stop_modem_ = false;
  std::string stop_error_;  // why the last stop failed, for the disconnect reply
  int lease_fd_ = -1;       // shared hold on AERA's storage lock while mobile data is on
  bool idle_ = true;  // the worker holds nothing
  struct {
    bool pending = false;
    std::string pin, request, id;
  } pin_;
  std::string boot_id_, last_json_;
  unsigned token_ = 0;
};

// ---------------------------------------------------------------------------
// shared state helpers

void Provider::Publish() {
  const std::string json = StatusJson(st_, boot_id_);
  if (json == last_json_) return;
  if (WriteAtomic(kStatusPath, json)) last_json_ = json;
  else LOGE("cannot write %s: %s", kStatusPath, strerror(errno));
}

void Provider::SetState(const std::string &state, const std::string &message) {
  std::lock_guard<std::mutex> lock(mu_);
  st_.state = state;
  st_.message = message;
  Publish();
}

// Turns mobile data off and keeps the reason for the UI.
void Provider::Fail(const std::string &message) {
  LOGE("failed: %s", message.c_str());
  std::lock_guard<std::mutex> lock(mu_);
  want_ = false;
  want_gen_++;
  st_.enabled = false;
  st_.state = "off";
  st_.message = message;
  Publish();
  cv_.notify_all();
}

bool Provider::Alive(uint64_t gen) {
  std::lock_guard<std::mutex> lock(mu_);
  return want_ && want_gen_ == gen && !g_stop;
}

// Sleeps up to `ms`, or less when the request changes. False means stop.
bool Provider::Pause(uint64_t gen, int ms) {
  std::unique_lock<std::mutex> lock(mu_);
  cv_.wait_for(lock, milliseconds(ms), [&] { return !want_ || want_gen_ != gen || g_stop; });
  return want_ && want_gen_ == gen && !g_stop;
}

std::string Provider::NewToken() {
  return std::to_string(getpid()) + "-" + std::to_string(++token_);
}

// ---------------------------------------------------------------------------
// commands

std::string Provider::Handle(const std::string &command) {
  const size_t space = command.find(' ');
  const std::string verb = command.substr(0, space);
  const std::string body = space == std::string::npos ? "" : command.substr(space + 1);
  if (verb == "connect") return Connect(body);
  if (verb == "disconnect") return Disconnect(true);
  if (verb == "disconnect-async") return Disconnect(false);
  if (verb == "verify-pin") return VerifyPin(body);
  return "Unknown command";
}

std::string Provider::Connect(const std::string &body) {
  std::map<std::string, std::string> args;
  if (!aera::json::ParseFlat(body, &args)) return "Invalid request";
  const std::string apn = args.count("apn") ? args["apn"] : "";
  const int sub = args.count("subscription") ? atoi(args["subscription"].c_str()) : 0;
  if (apn.size() > 100 || apn.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") !=
                              std::string::npos || sub < 0 || sub > 2)
    return "Invalid APN or SIM selection";
  std::lock_guard<std::mutex> lock(mu_);
  if (want_ && want_apn_ == apn && want_sub_ == sub) return "OK";
  if (!AcquireLease()) return "Finish the current storage operation first";
  want_ = true;
  want_apn_ = apn;
  want_sub_ = sub;
  want_gen_++;
  stop_modem_ = false;
  st_.enabled = true;
  st_.state = "enabling";
  st_.message = "Starting mobile data";
  st_.result_outcome.clear();
  Publish();
  cv_.notify_all();
  return "OK";
}

std::string Provider::Disconnect(bool wait) {
  std::unique_lock<std::mutex> lock(mu_);
  want_ = false;
  want_gen_++;
  if (wait) {
    stop_modem_ = true;
    stop_error_.clear();
  }
  st_.enabled = false;
  if (!idle_) {
    st_.state = "stopping";
    st_.message = "Stopping mobile data";
  }
  Publish();
  cv_.notify_all();
  if (!wait) return "OK";
  // The modem reads its firmware lazily, so a caller that is about to write
  // those partitions needs it stopped for good, not just disconnected.
  const bool done = cv_.wait_for(lock, std::chrono::seconds(64), [&] { return idle_ && !stop_modem_; });
  if (!done) return "Mobile data did not stop in time. Reboot recovery before flashing";
  return stop_error_.empty() ? "OK" : stop_error_;
}

std::string Provider::VerifyPin(const std::string &body) {
  std::map<std::string, std::string> args;
  if (!aera::json::ParseFlat(body, &args)) return "Invalid request";
  const std::string pin = args["pin"], request = args["request"], id = args["id"];
  std::string result;
  if (pin.size() < 4 || pin.size() > 8 || pin.find_first_not_of("0123456789") != std::string::npos) {
    result = "Enter a 4 to 8 digit PIN for the selected SIM";
  } else {
    std::lock_guard<std::mutex> lock(mu_);
    if (st_.state != "pin_required" || request != st_.pin_request || (!st_.sim_id.empty() && id != st_.sim_id))
      result = "The SIM is not waiting for a PIN";
    else if (st_.pin_retries <= 0) result = "No PIN attempts are left";
    else if (pin_.pending) result = "A PIN is already being verified";
    else {
      pin_.pending = true;
      pin_.pin = pin;
      pin_.request = request;
      pin_.id = id;
      cv_.notify_all();
      result = "OK";
    }
  }
  return result;
}

// ---------------------------------------------------------------------------
// the worker: bring-up, monitoring, tear-down

void Provider::Worker() {
  Session s;
  uint64_t gen = 0;
  for (;;) {
    bool want;
    {
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait_for(lock, milliseconds(500), [&] { return g_stop || want_gen_ != gen || (want_ && s.connected); });
      if (g_stop) want_ = false;
      want = want_;
      if (want && want_gen_ != gen) {
        // a new request replaces whatever is up
        gen = want_gen_;
        idle_ = false;
        lock.unlock();
        if (s.open) TearDown(s);
        if (!BringUp(s, gen) && Alive(gen)) Fail("Mobile data could not start");
        continue;
      }
    }
    if (!want) {
      if (s.open || s.connected || stop_modem_ || !idle_) TearDown(s);
      if (g_stop) return;
      continue;
    }
    Monitor(s, gen);
  }
}

bool Provider::PrepareStack(uint64_t gen) {
  if (access("/sys/class/net/rmnet_ipa0", F_OK) == 0 && Trim(ReadFile(kModemState)) == "running") return true;
  SetState("enabling", "Starting the modem");
  const pid_t pid = fork();
  if (pid < 0) return false;
  if (pid == 0) {
    execl("/system/bin/sh", "sh", kPrepScript, static_cast<char *>(nullptr));
    _exit(127);
  }
  for (int waited = 0; waited < 190 * 4; waited++) {
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == pid) {
      if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;
      LOGE("prep script failed: %d", status);
      return false;
    }
    if (!Alive(gen)) {
      kill(pid, SIGTERM);
      waitpid(pid, nullptr, 0);
      return false;
    }
    usleep(250 * 1000);
  }
  kill(pid, SIGKILL);
  waitpid(pid, nullptr, 0);
  return false;
}

bool Provider::OpenClients(Session &s, uint64_t gen) {
  struct Entry { Client *client; uint32_t service; const char *name; };
  const Entry entries[] = {{&s.dms, kDms, "DMS"}, {&s.nas, kNas, "NAS"}, {&s.uim, kUim, "UIM"},
                           {&s.dpm, kDpm, "DPM"}, {&s.wda, kWda, "WDA"}, {&s.wds, kWds, "WDS"}};
  for (const Entry &e : entries) {
    std::string error;
    int tries = 0;
    while (!e.client->Open(e.service, 3000, &error)) {
      if (!Alive(gen)) return false;
      if (++tries >= 20) {
        LOGE("%s: %s", e.name, error.c_str());
        Fail("The modem did not come up");
        return false;
      }
    }
  }
  s.open = true;
  return true;
}

// Reads every slot's state and the primary slot. Sets Status::sims.
bool Provider::ReadSlots(Session &s, std::vector<Slot> *slots, UimStatus *status) {
  UimStatus us;
  std::string error;
  if (!UimGetCardStatus(s.uim, &us, &error)) {
    LOGE("card status: %s", error.c_str());
    return false;
  }
  *status = us;
  slots->assign(us.slots.size(), Slot());
  std::vector<SimInfo> sims;
  for (size_t i = 0; i < us.slots.size(); i++) {
    const UimSlot &card = us.slots[i];
    Slot &out = (*slots)[i];
    if (card.card_state != 1) {
      s.sim_ids.erase(static_cast<int>(i));
      continue;
    }
    out.present = true;
    out.state = "preparing";
    const UimApp *app = nullptr;
    for (uint8_t type : {2, 1})
      for (const UimApp &a : card.apps)
        if (!app && a.type == type) app = &a;
    if (app) {
      out.aid = app->aid;
      out.app_type = app->type;
      out.app_state = app->state;
      switch (app->state) {
        case kAppReady: out.state = "ready"; break;
        case kAppPinRequired: out.state = "pin_required"; out.retries = app->pin1_retries; break;
        case kAppPukRequired: out.state = "puk_required"; out.retries = app->puk1_retries; break;
        case kAppPinBlocked: out.state = "blocked"; out.retries = 0; break;
        default: break;
      }
    }
    // AERA keys a saved PIN with this id. It is a hash of the card number,
    // so the number itself never leaves this process.
    if (!s.sim_ids.count(static_cast<int>(i))) {
      std::vector<uint8_t> iccid;
      if (UimReadIccid(s.uim, static_cast<uint8_t>(6 + i), &iccid, nullptr)) {
        std::string hex;
        char two[4];
        for (uint8_t b : iccid) {
          snprintf(two, sizeof(two), "%02x", b);
          hex += two;
        }
        s.sim_ids[static_cast<int>(i)] = aera::Sha256Hex("aera-sim:" + hex);
      }
    }
    SimInfo info;
    info.slot = static_cast<int>(i) + 1;
    info.retries = out.retries;
    info.state = out.state;
    if (s.sim_ids.count(static_cast<int>(i))) info.id = s.sim_ids[static_cast<int>(i)];
    sims.push_back(info);
  }
  std::lock_guard<std::mutex> lock(mu_);
  st_.sims = sims;
  Publish();
  return true;
}

// Chooses the SIM, and waits for it to be usable. Asks for the PIN when needed.
bool Provider::UnlockSim(Session &s, uint64_t gen) {
  int sub;
  {
    std::lock_guard<std::mutex> lock(mu_);
    sub = want_sub_;
  }
  bool activated = false;
  for (int round = 0; round < 60; round++) {
    std::vector<Slot> slots;
    UimStatus card;
    if (!ReadSlots(s, &slots, &card)) {
      if (!Pause(gen, 1000)) return false;
      continue;
    }
    int index = -1;
    if (sub == 0) {
      const int primary = card.primary_slot;
      if (primary >= 0 && primary < static_cast<int>(slots.size()) && slots[primary].present) index = primary;
      for (size_t i = 0; index < 0 && i < slots.size(); i++)
        if (slots[i].present) index = static_cast<int>(i);
    } else if (sub - 1 < static_cast<int>(slots.size()) && slots[sub - 1].present) {
      index = sub - 1;
    }
    if (index < 0) {
      // Right after the modem starts the card has not been read yet.
      if (round < 30) {
        if (!Pause(gen, 1000)) return false;
        continue;
      }
      Fail(sub == 0 ? "No SIM card found" : "No SIM card in the selected slot");
      return false;
    }
    const Slot &slot = slots[index];
    s.slot = index;
    s.aid = slot.aid;
    const std::string id = s.sim_ids.count(index) ? s.sim_ids[index] : "";
    {
      std::lock_guard<std::mutex> lock(mu_);
      st_.sim_slot = index + 1;
      st_.subscription = index + 1;
      st_.sim_id = id;
      st_.sim_state = slot.state;
      st_.pin_retries = slot.retries;
      Publish();
    }
    // which subscription the modem uses this card for, if any
    const int assigned = card.primary_slot == index ? 1 : card.secondary_slot == index ? 2 : 0;
    // The first slot is the modem's default. Any other card must belong to a
    // subscription, or the data would leave through the first SIM.
    if (slot.state == "ready" && (assigned || index == 0)) {
      s.subscription = assigned ? assigned : 1;
      LOGI("the SIM in slot %d is ready, subscription %d", index + 1, s.subscription);
      return true;
    }
    if (slot.state == "puk_required") {
      Fail("The SIM is locked and needs its PUK code. Unlock it in Android");
      return false;
    }
    if (slot.state == "blocked") {
      Fail("The SIM is blocked");
      return false;
    }
    if (slot.state == "pin_required") {
      if (slot.retries <= 0) {
        Fail("No PIN attempts are left");
        return false;
      }
      std::string request;
      {
        std::unique_lock<std::mutex> lock(mu_);
        if (st_.pin_request.empty() || st_.state != "pin_required") {
          st_.pin_request = NewToken();
          st_.pin_attempt = 0;
        }
        request = st_.pin_request;
        st_.state = "pin_required";
        st_.message = "Enter the SIM PIN";
        Publish();
        cv_.wait(lock, [&] { return pin_.pending || !want_ || want_gen_ != gen || g_stop; });
        if (!pin_.pending) return false;
        st_.state = "verifying_pin";
        st_.message = "Verifying the SIM PIN";
        Publish();
      }
      std::string pin;
      {
        std::lock_guard<std::mutex> lock(mu_);
        pin = pin_.pin;
        SecureWipe(&pin_.pin[0], pin_.pin.size());
        pin_.pin.clear();
      }
      std::string error;
      uint8_t left = 255, unblock = 255;
      const PinOutcome outcome = UimVerifyPin(s.uim, static_cast<uint8_t>(6 + index), slot.aid, pin, &left, &unblock, &error);
      SecureWipe(&pin[0], pin.size());
      {
        std::lock_guard<std::mutex> lock(mu_);
        pin_.pending = false;
        st_.result_id = id;
        st_.result_request = request;
        st_.result_outcome = outcome == PinOutcome::kAccepted ? "success" : outcome == PinOutcome::kRejected ? "failed" : "unknown";
        if (outcome != PinOutcome::kAccepted) {
          st_.pin_attempt++;
          if (left != 255) st_.pin_retries = left;
          st_.state = "pin_required";
          st_.message = outcome == PinOutcome::kRejected ? "SIM PIN verification failed" : "SIM PIN result unknown";
        } else {
          st_.pin_request.clear();
        }
        Publish();
      }
      LOGI("PIN %s", st_.result_outcome.c_str());
      continue;  // read the card again: ready, still locked, or out of attempts
    }
    // A card the modem does not use yet (a second SIM is the usual case) is
    // given to a free subscription once, after the modem had time to do it itself.
    if (!assigned && !activated && round >= 6 && (slot.app_state == kAppDetected || slot.app_state == kAppReady) &&
        !slot.aid.empty()) {
      activated = true;
      const int free_sub = card.primary_slot < 0 ? 1 : card.secondary_slot < 0 ? 2 : 0;
      if (!free_sub) {
        Fail("Both data subscriptions are used by other SIMs");
        return false;
      }
      SetState("enabling", "Activating the SIM");
      LOGI("giving the SIM in slot %d to subscription %d", index + 1, free_sub);
      std::string error;
      if (!UimActivateApp(s.uim, free_sub == 2 ? 2 : 0, static_cast<uint8_t>(index + 1), slot.aid, &error))
        LOGE("activate SIM: %s", error.c_str());
    }
    if (!Pause(gen, 1000)) return false;  // the card is still starting up
  }
  Fail("The SIM did not become ready");
  return false;
}

// Sends the data call and the registration queries to the SIM that was chosen.
// The primary subscription is the modem's default, so a refusal there changes
// nothing; for the second one it means the data would go out on the wrong SIM.
bool Provider::BindSubscription(Session &s) {
  const uint32_t sub = static_cast<uint32_t>(s.subscription);
  std::string error;
  uint32_t bound = 0;
  bool ok = WdsBindSubscription(s.wds, sub, &error) && WdsGetBoundSubscription(s.wds, &bound, &error);
  if (ok && bound != sub) {
    SetError(&error, "the modem bound subscription %u", bound);
    ok = false;
  }
  ok = ok && NasBindSubscription(s.nas, static_cast<uint8_t>(sub - 1), &error);
  if (ok) {
    LOGI("data and registration are bound to subscription %u", sub);
    return true;
  }
  LOGE("bind subscription %u: %s", sub, error.c_str());
  if (sub == 1) return true;
  Fail("The modem would not select that SIM for data");
  return false;
}

bool Provider::WaitRegistered(Session &s, uint64_t gen) {
  SetState("scanning", "Searching for a network");
  for (int i = 0; i < 90; i++) {
    NasServing serving;
    std::string error;
    if (NasGetServingSystem(s.nas, &serving, &error)) {
      Refresh(s);
      if (serving.registration == 1 && serving.ps_attach == 1) return true;
      if (serving.registration == 3) {
        Fail("The network refused the registration");
        return false;
      }
    }
    if (!Pause(gen, 1000)) return false;
  }
  Fail("No mobile network found");
  return false;
}

// Reads registration and signal into the status.
void Provider::Refresh(Session &s) {
  NasServing serving;
  NasSignal signal;
  std::string error;
  const bool have_serving = NasGetServingSystem(s.nas, &serving, &error);
  const bool have_signal = NasGetSignal(s.nas, &signal, &error);
  std::lock_guard<std::mutex> lock(mu_);
  if (have_serving) {
    st_.registered = serving.registration == 1;
    st_.technology = st_.registered && !serving.radios.empty() ? NasRadioName(serving.radios[0]) : "";
    st_.operator_name = serving.operator_name;
    if (st_.operator_name.empty() && serving.mcc) {
      char plmn[16];
      snprintf(plmn, sizeof(plmn), "%03u-%02u", serving.mcc, serving.mnc);
      st_.operator_name = plmn;
    }
  }
  if (have_signal) {
    st_.signal_valid = signal.valid;
    st_.signal_dbm = signal.dbm;
    st_.bars = SignalBars(signal);
  }
  Publish();
}

bool Provider::BringUp(Session &s, uint64_t gen) {
  std::string error;
  if (!PrepareStack(gen)) {
    if (Alive(gen)) Fail("The modem could not be started");
    return false;
  }
  SetState("enabling", "Waiting for the modem");
  s.wda_done = false;
  if (!OpenClients(s, gen)) return false;
  uint8_t mode = 0xff;
  if (!DmsGetOperatingMode(s.dms, &mode, &error) || mode != kModeOnline) {
    if (!DmsSetOperatingMode(s.dms, kModeOnline, &error)) {
      Fail("The modem would not go online");
      return false;
    }
  }
  if (!UnlockSim(s, gen)) return false;
  if (!BindSubscription(s)) return false;
  if (!WaitRegistered(s, gen)) return false;
  if (!ConnectData(s)) return false;
  return true;
}

void Provider::ApplyResolver(Session &s) {
  std::vector<std::string> list;
  for (uint32_t v : {s.settings.dns1, s.settings.dns2}) {
    if (!v) continue;
    const std::string text = Ipv4Text(v);
    if (std::find(list.begin(), list.end(), text) == list.end()) list.push_back(text);
  }
  if (list.empty()) {
    LOGI("the network gave no DNS server, the resolver is left alone");
    return;
  }
  std::string servers;
  for (const std::string &d : list) servers += "nameserver " + d + "\n";
  s.resolver_before = ReadFile(kResolver);
  if (!WriteResolver(servers)) LOGE("cannot write %s", kResolver);
  s.resolver_ours = servers;
  s.resolver_set = true;
  __system_property_set("net.dns1", list[0].c_str());
  __system_property_set("net.dns2", list[list.size() > 1 ? 1 : 0].c_str());
  __system_property_set("net.rmnet_data0.ipaddress", Ipv4Text(s.settings.address).c_str());
  __system_property_set("net.rmnet_data0.gateway", Ipv4Text(s.settings.gateway).c_str());
  __system_property_set("net.rmnet_data0.dns1", list[0].c_str());
}

// Wi-Fi comes and goes while mobile data stays up. While Wi-Fi is connected it
// owns the resolver; when it is not, the carrier's DNS is used and a default
// route that Wi-Fi left behind is removed, because it would swallow the traffic.
void Provider::UpdateNetwork(Session &s) {
  if (!s.connected) return;
  if (WifiConnected()) {
    RestoreResolver(s);
    return;
  }
  RemoveStaleWifiRoutes(s);
  if (!s.resolver_set) ApplyResolver(s);
}

void Provider::RemoveStaleWifiRoutes(Session &s) {
  std::istringstream in(ReadFile("/proc/net/route"));
  std::string line;
  std::getline(in, line);  // header
  while (std::getline(in, line)) {
    char iface[32];
    unsigned destination = 1, gateway = 0, flags = 0, metric = 0;
    int refs = 0, use = 0;
    if (sscanf(line.c_str(), "%31s %x %x %x %d %d %u", iface, &destination, &gateway, &flags, &refs, &use,
               &metric) != 7 || destination != 0 || !(flags & 1) || strncmp(iface, "wlan", 4) != 0)
      continue;
    if (Trim(ReadFile(std::string("/sys/class/net/") + iface + "/carrier")) == "1") continue;
    const int index = net::LinkIndex(iface);
    if (index > 0) net::DefaultRoute4(s.nl, false, index, gateway, metric, nullptr);
  }
}

// Puts back what was there, unless Wi-Fi has written its own since.
void Provider::RestoreResolver(Session &s) {
  if (!s.resolver_set) return;
  s.resolver_set = false;
  if (ReadFile(kResolver) != s.resolver_ours) return;
  WriteResolver(s.resolver_before);
  std::vector<std::string> lines;
  std::istringstream in(s.resolver_before);
  for (std::string line; std::getline(in, line);)
    if (line.rfind("nameserver ", 0) == 0) lines.push_back(line.substr(11));
  __system_property_set("net.dns1", lines.size() > 0 ? lines[0].c_str() : "");
  __system_property_set("net.dns2", lines.size() > 1 ? lines[1].c_str() : "");
  __system_property_set("net.rmnet_data0.ipaddress", "");
  __system_property_set("net.rmnet_data0.gateway", "");
  __system_property_set("net.rmnet_data0.dns1", "");
}

bool Provider::ConnectData(Session &s) {
  std::string error, apn;
  {
    std::lock_guard<std::mutex> lock(mu_);
    apn = want_apn_;
  }
  SetState("connecting", "Connecting to the network");
  aera::cell::IpaPipes pipes;
  if (!aera::cell::QueryIpa(&pipes, &error)) {
    LOGE("IPA: %s", error.c_str());
    Fail("The data path could not be set up");
    return false;
  }
  if (!s.wda_done) {
    // The modem learns the AP's pipes first, then the data format.
    if (!DpmOpenPort(s.dpm, kEndpointEmbedded, pipes.epid, pipes.consumer, pipes.producer, &error)) {
      LOGE("data port: %s", error.c_str());
      Fail("The modem would not open the data port");
      return false;
    }
    WdaFormat want, applied;
    want.endpoint_iface = pipes.epid;
    if (!WdaSetDataFormat(s.wda, want, &applied, &error)) {
      LOGE("data format: %s", error.c_str());
      Fail("The modem would not accept the data format");
      return false;
    }
    // The IPA pipes below are set up for exactly this format. Anything else
    // leaves the downlink dead or crashes the kernel at the first packet.
    if (applied.link_layer != want.link_layer || applied.ul_protocol != want.ul_protocol ||
        applied.dl_protocol != want.dl_protocol) {
      LOGE("data format: the modem answered %u/%u/%u", applied.link_layer, applied.ul_protocol, applied.dl_protocol);
      Fail("The modem would not accept the data format");
      return false;
    }
    s.wda_done = true;
  }
  if (!WdsBindMuxDataPort(s.wds, kEndpointEmbedded, pipes.epid, static_cast<uint8_t>(aera::cell::kMux), &error)) {
    LOGE("bind mux: %s", error.c_str());
    Fail("The modem would not open the data port");
    return false;
  }
  if (!WdsSetIpFamily(s.wds, 4, &error)) LOGI("ip family: %s", error.c_str());
  WdsStart start;
  if (!WdsStartNetwork(s.wds, apn, 4, &start, &error)) {
    LOGE("start network: %s", error.c_str());
    Fail(aera::cell::CallFailureText(start.end_type, start.end_reason));
    return false;
  }
  s.handle = start.handle;
  WdsSettings settings;
  if (!WdsGetSettings(s.wds, &settings, &error) || !settings.address) {
    LOGE("settings: %s", error.c_str());
    WdsStopNetwork(s.wds, s.handle, nullptr);
    Fail("The network gave no address");
    return false;
  }
  if (settings.mtu && (settings.mtu < 576 || settings.mtu > 9000)) {
    LOGE("the network gave an unusable MTU");
    WdsStopNetwork(s.wds, s.handle, nullptr);
    Fail("The network gave unusable link settings");
    return false;
  }
  s.settings = settings;
  s.prefix = net::PrefixLength(settings.mask) ? net::PrefixLength(settings.mask) : 32;
  s.address = htonl(settings.address);
  const int real = net::LinkIndex(aera::cell::kRealDev);
  if (!aera::cell::EnsureLink(s.nl, &s.link, &error) || !net::SetLink(s.nl, real, true, 0, &error) ||
      !net::SetLink(s.nl, s.link, true, settings.mtu ? static_cast<int>(settings.mtu) : 0, &error) ||
      !net::AddAddress4(s.nl, s.link, s.address, s.prefix, &error) || !aera::cell::ApplyIpaFormats(&error) ||
      !net::DefaultRoute4(s.nl, true, s.link, 0, kRouteMetric, &error)) {
    LOGE("configure link: %s", error.c_str());
    WdsStopNetwork(s.wds, s.handle, nullptr);
    Fail("The data link could not be configured");
    return false;
  }
  s.connected = true;
  s.down_checks = 0;
  UpdateNetwork(s);
  {
    std::lock_guard<std::mutex> lock(mu_);
    st_.connected = true;
    st_.state = "connected";
    st_.message = "Connected";
    st_.address = Ipv4Text(settings.address);
    st_.interface = aera::cell::kLinkName;
    Publish();
  }
  LOGI("connected");
  return true;
}

void Provider::Monitor(Session &s, uint64_t gen) {
  // Wi-Fi comes and goes between the slower modem checks
  for (int i = 0; i < 8; i++) {
    if (!Pause(gen, 250)) return;
    UpdateNetwork(s);
  }
  if (s.dms.lost() || s.nas.lost() || s.uim.lost() || s.dpm.lost() || s.wda.lost() || s.wds.lost()) {
    // the modem restarted: nothing it knew survives, so start over
    LOGI("modem restarted, reconnecting");
    SetState("enabling", "The modem restarted");
    TearDown(s);
    {
      std::lock_guard<std::mutex> lock(mu_);
      st_.enabled = true;
    }
    if (!BringUp(s, gen) && Alive(gen)) Fail("The modem restarted and mobile data could not resume");
    return;
  }
  Refresh(s);
  uint8_t status = 0;
  std::string error;
  if (!s.connected) return;
  if (WdsGetPacketStatus(s.wds, &status, &error) && status == 1) {
    if (++s.down_checks < 2) return;
    LOGI("the data call dropped");
    s.down_checks = 0;
    if (s.link > 0) {
      net::DefaultRoute4(s.nl, false, s.link, 0, kRouteMetric, nullptr);
      net::FlushAddresses4(s.nl, s.link, s.address, s.prefix);
    }
    s.connected = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      st_.connected = false;
      st_.address.clear();
    }
    if (++s.retries > 3) {
      Fail("The mobile data connection was lost");
      return;
    }
    if (!Pause(gen, 3000)) return;
    if (!ConnectData(s) && Alive(gen)) Fail("The mobile data connection was lost");
  } else {
    s.down_checks = 0;
    s.retries = 0;
  }
}

// Stops the modem unless Wi-Fi is using it, and lets go of what it held. False
// means a flash must not start: AERA then refuses it and tells the user to reboot.
bool Provider::StopModem(std::string *error) {
  if (Wlan0Present()) {
    LOGI("Wi-Fi is up, the modem stays running");
    return true;
  }
  if (Trim(ReadFile(kModemState)) == "running") {
    LOGI("stopping the modem");
    WriteFile(kModemState, "stop");
  }
  for (int i = 0; i < 200 && Trim(ReadFile(kModemState)) != "offline"; i++) usleep(50 * 1000);
  if (Trim(ReadFile(kModemState)) != "offline") {
    *error = "Modem shutdown failed. Reboot recovery before flashing";
    return false;
  }
  return ReleaseModemStorage(error);
}

// With the modem down, the storage helpers and the firmware mount only keep its
// partitions busy. The prep scripts start and mount them again when needed. The
// pd-mapper stays, because the audio stack shares it. The mount is shared with
// the audio DSP and Wi-Fi, so it stays while one of them runs.
bool Provider::ReleaseModemStorage(std::string *error) {
  const std::string other = OtherProcessorRunning();
  if (!other.empty()) {
    LOGI("%s is running, the firmware mount and the storage helpers stay", other.c_str());
    return true;
  }
  for (const char *name : {"wlan_tftp_server", "wlan_rmt_storage"}) __system_property_set("ctl.stop", name);
  for (int i = 0; i < 50 && (ServiceRunning("wlan_tftp_server") || ServiceRunning("wlan_rmt_storage")); i++)
    usleep(100 * 1000);
  // the bind mount first, it sits on top of the partition mount
  for (const char *dir : {"/vendor/firmware_mnt", "/firmware"}) {
    for (int n = 0; n < 3 && IsMountPoint(dir); n++) {
      if (umount(dir) != 0) {
        LOGE("cannot unmount %s: %s", dir, strerror(errno));
        *error = "Cannot release the modem firmware. Reboot recovery before flashing";
        return false;
      }
    }
  }
  return true;
}

// AERA holds this lock exclusively while it flashes, restores or wipes. Holding
// it shared while mobile data is on lets AERA know the modem is still running,
// and a connect during that work is refused.
bool Provider::AcquireLease() {
  if (lease_fd_ >= 0) return true;
  const int fd = open(kLeasePath, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) return false;
  if (flock(fd, LOCK_SH | LOCK_NB) != 0) {
    close(fd);
    return false;
  }
  lease_fd_ = fd;
  return true;
}

void Provider::ReleaseLease() {
  if (lease_fd_ >= 0) close(lease_fd_);
  lease_fd_ = -1;
}

void Provider::TearDown(Session &s) {
  {
    // after a failure the UI keeps showing why, so only announce a stop
    std::lock_guard<std::mutex> lock(mu_);
    if (want_ || st_.message == "Mobile data is off" || st_.state != "off") {
      st_.state = "stopping";
      st_.message = "Stopping mobile data";
      Publish();
    }
  }
  std::string error;
  if (s.connected && s.wds.is_open()) WdsStopNetwork(s.wds, s.handle, &error);
  if (s.link > 0) {
    net::DefaultRoute4(s.nl, false, s.link, 0, kRouteMetric, nullptr);
    if (s.address) net::FlushAddresses4(s.nl, s.link, s.address, s.prefix);
    net::SetLink(s.nl, s.link, false, 0, nullptr);
  }
  RestoreResolver(s);
  s.dms.Close();
  s.nas.Close();
  s.uim.Close();
  s.dpm.Close();
  s.wda.Close();
  s.wds.Close();
  s.open = s.connected = false;
  s.handle = 0;
  s.address = 0;
  s.sim_ids.clear();
  bool stop;
  {
    std::lock_guard<std::mutex> lock(mu_);
    stop = stop_modem_ && !want_;
  }
  std::string stop_failure;
  if (stop && !StopModem(&stop_failure)) LOGE("%s", stop_failure.c_str());
  std::lock_guard<std::mutex> lock(mu_);
  if (!want_) {
    st_.connected = false;
    st_.registered = false;
    st_.signal_valid = false;
    st_.bars = -1;
    st_.technology.clear();
    st_.operator_name.clear();
    st_.address.clear();
    st_.interface.clear();
    st_.pin_request.clear();
    if (!stop_failure.empty()) {
      st_.state = "off";
      st_.message = stop_failure;
    } else if (st_.state == "stopping") {
      st_.state = "off";
      st_.message = "Mobile data is off";
    }
    // After a failed stop the lock stays held, so AERA keeps refusing to flash
    if (stop_failure.empty()) ReleaseLease();
    if (stop) {
      stop_error_ = stop_failure;
      stop_modem_ = false;
    }
    // a stop that was asked for while this ran is done by the next round
    idle_ = !stop_modem_;
  }
  Publish();
  cv_.notify_all();
}

// ---------------------------------------------------------------------------
// socket

void Provider::Run() {
  mkdir(kStateDir, 0700);
  boot_id_ = Trim(ReadFile("/proc/sys/kernel/random/boot_id"));
  {
    std::lock_guard<std::mutex> lock(mu_);
    Publish();
  }
  std::thread worker([this] { Worker(); });

  const int server = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  snprintf(address.sun_path, sizeof(address.sun_path), "%s", kSocketPath);
  unlink(kSocketPath);
  if (server < 0 || bind(server, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
      chmod(kSocketPath, 0660) != 0 || listen(server, 8) != 0) {
    LOGE("cannot listen on %s: %s", kSocketPath, strerror(errno));
    g_stop = true;
    cv_.notify_all();
    worker.join();
    return;
  }
  LOGI("ready");
  while (!g_stop) {
    pollfd p{server, POLLIN, 0};
    if (poll(&p, 1, 500) <= 0) continue;
    const int client = accept4(server, nullptr, nullptr, SOCK_CLOEXEC);
    if (client < 0) continue;
    std::thread([this, client] {
      timeval timeout{2, 0};
      setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      char buffer[1024];
      const ssize_t n = recv(client, buffer, sizeof(buffer) - 1, 0);
      if (n > 0) {
        std::string reply = Handle(std::string(buffer, static_cast<size_t>(n)));
        if (reply.size() > 1000) reply.resize(1000);
        send(client, reply.data(), reply.size(), MSG_NOSIGNAL);
      }
      SecureWipe(buffer, sizeof(buffer));
      close(client);
    }).detach();
  }
  close(server);
  unlink(kSocketPath);
  {
    std::lock_guard<std::mutex> lock(mu_);
    want_ = false;
    want_gen_++;
  }
  cv_.notify_all();
  worker.join();
}

void OnSignal(int) { g_stop = true; }

}  // namespace

int main() {
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, OnSignal);
  signal(SIGINT, OnSignal);
  Provider provider;
  provider.Run();
  return 0;
}
