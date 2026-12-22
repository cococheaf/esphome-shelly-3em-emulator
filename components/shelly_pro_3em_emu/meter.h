#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace esphome::shelly_pro_3em_emu {

struct Sample {
  float value{NAN};
  uint64_t received_ms{0};

  bool valid() const { return std::isfinite(value); }
  uint64_t age_ms(uint64_t now) const { return now >= received_ms ? now - received_ms : 0; }
  bool outdated(uint64_t now, uint32_t limit) const { return valid() && age_ms(now) > limit; }
};

struct PhaseSamples {
  Sample voltage, current, power, power_factor, import_energy, export_energy;
};

struct MeterSnapshot {
  bool connected{false};
  Sample power, import_energy, export_energy, frequency;
  std::array<PhaseSamples, 3> phases{};

  // Preserve callbacks that arrive during the initial subscription handshake, but never
  // carry cached HA states across a disconnect. Unavailable readings remain NaN, not zero.
  void set_connected(bool subscribed) {
    if (connected && !subscribed)
      *this = MeterSnapshot{};
    connected = subscribed;
  }
  bool ready(uint64_t now, uint32_t limit, bool strict) const {
    return connected && power.valid() && !(strict && power.outdated(now, limit));
  }
  float current_sum() const {
    float sum = 0;
    for (const auto &phase : phases)
      sum += phase.current.value;
    return sum;
  }
  float apparent_sum() const {
    float sum = 0;
    for (const auto &phase : phases)
      sum += phase.voltage.value * phase.current.value;
    return sum;
  }
};

// One sample at either end of the 30-minute window. No heap, flash writes or clock dependency.
class PowerHistory {
 public:
  static constexpr uint32_t STEP_S = 5;
  static constexpr size_t CAPACITY = 30 * 60 / STEP_S + 1;
  static constexpr int32_t GAP = std::numeric_limits<int32_t>::min();

  bool due(uint32_t seconds) const { return count_ == 0 || seconds / STEP_S != bucket_; }
  void record(uint32_t seconds, float watts) {
    const uint32_t next = seconds / STEP_S;
    if (count_ && next == bucket_)
      return;
    if (count_) {
      uint32_t skipped = next - bucket_ - 1;
      if (skipped >= CAPACITY)
        skipped = CAPACITY - 1;
      while (skipped--)
        append_(GAP);
    }
    bucket_ = next;
    append_(std::isfinite(watts) && std::abs(watts) < 2147483648.0f ?
            static_cast<int32_t>(std::round(watts)) : GAP);
  }
  size_t size() const { return count_; }
  uint32_t end_s() const { return bucket_ * STEP_S; }
  int32_t at(size_t index) const { return values_[(head_ + CAPACITY - count_ + index) % CAPACITY]; }

 private:
  void append_(int32_t value) {
    values_[head_] = value;
    head_ = (head_ + 1) % CAPACITY;
    if (count_ < CAPACITY)
      count_++;
  }
  std::array<int32_t, CAPACITY> values_{};
  uint32_t bucket_{0};
  size_t head_{0}, count_{0};
};

}  // namespace esphome::shelly_pro_3em_emu
