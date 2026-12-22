#pragma once

#include <ArduinoJson.h>
#include "control.h"
#include "mqtt_trace.h"

namespace esphome::shelly_pro_3em_emu {

inline void capture_fields(TraceMessage &message, JsonObjectConst data) {
  if (data.isNull())
    return;
  for (size_t i = 0; i < message.values.size(); i++) {
    auto value = data[METER_FIELDS[i]];
    if (value.isUnbound())
      continue;
    message.fields |= uint32_t{1} << i;
    message.values[i] = value.is<float>() ? value.as<float>() : NAN;
  }
}

// Stream one bounded row at a time. ArduinoJson 7 resets String destinations on every call.
template<typename Sink>
bool write_trace(const MqttTrace &snapshot, uint32_t boot_id, uint32_t seconds, Sink send) {
  char buffer[1280];
  const int count = snprintf(buffer, sizeof(buffer), "{\"boot_id\":%lu,\"uptime_s\":%lu,\"messages\":[",
                             static_cast<unsigned long>(boot_id), static_cast<unsigned long>(seconds));
  if (count < 0 || !send(buffer, count))
    return false;
  JsonDocument item;
  for (size_t i = 0; i < snapshot.size(); i++) {
    const TraceMessage &entry = snapshot.newest(i);
    item.clear();
    item["seq"] = entry.seq;
    item["uptime_s"] = entry.uptime_s;
    if (entry.timestamp)
      item["ts"] = entry.timestamp;
    item["dir"] = entry.incoming() ? "rx" : "tx";
    if (!entry.incoming())
      item["queued"] = entry.accepted;
    item["topic"] = entry.topic();
    item["bytes"] = entry.bytes;
    if (entry.method != nullptr)
      item["method"] = entry.method;
    if (entry.error)
      item["error"] = entry.error;
    if (entry.route == Route::EM || entry.route == Route::NOTIFY_EM)
      item["component"] = "em:0";
    if (entry.route == Route::ENERGY || entry.route == Route::NOTIFY_ENERGY)
      item["component"] = "emdata:0";
    if (entry.fields) {
      auto fields = item["data"].to<JsonObject>();
      for (size_t j = 0; j < entry.values.size(); j++) {
        if (!(entry.fields & (uint32_t{1} << j)))
          continue;
        if (std::isfinite(entry.values[j]))
          fields[METER_FIELDS[j]] = entry.values[j];
        else
          fields[METER_FIELDS[j]] = nullptr;
      }
    }
    const size_t offset = i ? 1 : 0;
    buffer[0] = ',';
    const size_t n = offset + serializeJson(item, buffer + offset, sizeof(buffer) - offset);
    if (item.overflowed() || n >= sizeof(buffer) || !send(buffer, n))
      return false;
  }
  return send("]}", 2);
}

}  // namespace esphome::shelly_pro_3em_emu
