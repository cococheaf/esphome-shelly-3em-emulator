#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace esphome::shelly_pro_3em_emu {

inline constexpr const char *METHODS[] = {
    "Shelly.GetDeviceInfo", "Shelly.GetStatus", "Shelly.GetConfig", "Shelly.ListMethods",
    "Shelly.ListProfiles", "Shelly.GetComponents", "Shelly.Reboot", "EM.GetStatus", "EM.GetConfig",
    "EMData.GetStatus", "Mqtt.GetStatus", "Mqtt.GetConfig", "Mqtt.SetConfig",
    "MQTT.GetStatus", "MQTT.GetConfig", "MQTT.SetConfig", "Sys.GetStatus",
    "Sys.GetConfig", "WiFi.GetStatus", "WiFi.GetConfig", "WiFi.SetConfig", "WiFi.Scan",
    "Wifi.GetStatus", "Wifi.GetConfig", "Wifi.SetConfig", "Wifi.Scan",
};

inline const char *known_method(const char *method) {
  if (method == nullptr)
    return nullptr;
  for (const char *name : METHODS)
    if (!strcmp(method, name))
      return name;
  return nullptr;
}

inline const char *trace_method(const char *method) {
  if (method == nullptr)
    return nullptr;
  for (const char *name : {"announce", "status_update", "NotifyStatus"})
    if (!strcmp(method, name))
      return name;
  return known_method(method);
}

// The RPC protocol needs unauthenticated configuration during local onboarding.
// Keep the rule shared across both HTTP forms, WebSockets and the broker.
inline bool requires_pairing(const char *method) {
  return !strcmp(method, "Mqtt.SetConfig") || !strcmp(method, "MQTT.SetConfig") ||
         !strcmp(method, "Wifi.SetConfig") || !strcmp(method, "WiFi.SetConfig") ||
         !strcmp(method, "Wifi.Scan") || !strcmp(method, "WiFi.Scan") ||
         !strcmp(method, "Shelly.Reboot");
}

inline bool rpc_allowed(const char *method, bool local, bool pairing) {
  return !requires_pairing(method) || (local && pairing);
}

inline uint32_t deadline_after(uint32_t now, uint32_t delay) {
  const uint32_t value = now + delay;
  return value == 0 ? 1 : value;
}

class PairingWindow {
 public:
  static constexpr uint32_t DURATION_MS = 600000;
  void start(uint32_t now) { deadline_ = deadline_after(now, DURATION_MS); }
  void stop() { deadline_ = 0; }
  void close_soon(uint32_t now) {
    auto until = deadline_.load();
    if (until && static_cast<int32_t>(until - now) > 2000)
      deadline_.compare_exchange_strong(until, deadline_after(now, 2000));
  }
  uint32_t remaining(uint32_t now) const {
    auto until = deadline_.load();
    if (until == 0)
      return 0;
    if (static_cast<int32_t>(until - now) > 0)
      return until - now;
    deadline_.compare_exchange_strong(until, 0);
    return 0;
  }
 private:
  mutable std::atomic<uint32_t> deadline_{0};
};

}  // namespace esphome::shelly_pro_3em_emu
