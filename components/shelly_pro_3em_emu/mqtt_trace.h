#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace esphome::shelly_pro_3em_emu {

// Store only known numeric fields. Never retain raw topics, credentials, IDs or arbitrary payloads.
inline constexpr const char *METER_FIELDS[] = {
    "a_voltage", "a_current", "a_act_power", "a_aprt_power", "a_pf", "a_freq",
    "b_voltage", "b_current", "b_act_power", "b_aprt_power", "b_pf", "b_freq",
    "c_voltage", "c_current", "c_act_power", "c_aprt_power", "c_pf", "c_freq",
    "n_current", "total_current", "total_act_power", "total_aprt_power",
    "a_total_act_energy", "a_total_act_ret_energy", "b_total_act_energy", "b_total_act_ret_energy",
    "c_total_act_energy", "c_total_act_ret_energy", "total_act", "total_act_ret",
};
enum class Route : uint8_t {
  RPC, REPLY, COMMAND, BROADCAST, ANNOUNCE, GLOBAL_ANNOUNCE, FULL, EM, ENERGY, NOTIFY_EM, NOTIFY_ENERGY
};
struct TraceMessage {
  uint32_t seq{0}, uptime_s{0}, timestamp{0}, bytes{0}, fields{0};
  int32_t error{0};
  Route route{Route::RPC};
  bool accepted{false};
  const char *method{nullptr};  // Only names from a fixed allowlist.
  std::array<float, sizeof(METER_FIELDS) / sizeof(*METER_FIELDS)> values{};

  bool incoming() const { return route == Route::RPC || route == Route::COMMAND || route == Route::BROADCAST; }
  const char *topic() const {
    switch (route) {
      case Route::RPC: return "~/rpc";
      case Route::REPLY: return "<client>/rpc";
      case Route::COMMAND: return "~/command";
      case Route::BROADCAST: return "shellies/command";
      case Route::ANNOUNCE: return "~/announce";
      case Route::GLOBAL_ANNOUNCE: return "shellies/announce";
      case Route::FULL: return "~/status";
      case Route::EM: return "~/status/em:0";
      case Route::ENERGY: return "~/status/emdata:0";
      default: return "~/events/rpc";
    }
  }
};
static_assert(sizeof(TraceMessage) <= 176, "Bound the ten-message trace to under 2 KiB");
static_assert(sizeof(METER_FIELDS) / sizeof(*METER_FIELDS) <= 32, "Trace fields fit the presence mask");

class MqttTrace {
 public:
  static constexpr size_t CAPACITY = 10;
  void append(TraceMessage &message) {
    message.seq = ++sequence_;
    data_[next_] = message;
    next_ = (next_ + 1) % CAPACITY;
    if (count_ < CAPACITY)
      count_++;
  }
  size_t size() const { return count_; }
  const TraceMessage &newest(size_t index) const { return data_[(next_ + CAPACITY - index - 1) % CAPACITY]; }

 private:
  std::array<TraceMessage, CAPACITY> data_{};
  uint32_t sequence_{0};
  size_t count_{0}, next_{0};
};

}  // namespace esphome::shelly_pro_3em_emu
