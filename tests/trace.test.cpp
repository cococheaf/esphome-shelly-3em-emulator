#include <cassert>
#include <cstdio>
#include <limits>
#include <string>

#include "trace_json.h"

using namespace esphome::shelly_pro_3em_emu;

static std::string read_trace(const MqttTrace &log, JsonDocument &out) {
  std::string json;
  assert(write_trace(log, 42, 4567, [&](const char *bytes, size_t count) {
    json.append(bytes, count);
    return true;
  }));
  assert(deserializeJson(out, json) == DeserializationError::Ok);
  assert(out["boot_id"] == 42 && out["uptime_s"] == 4567);
  assert(out["messages"].size() == log.size());
  return json;
}

int main() {
  MqttTrace log;
  JsonDocument out;
  read_trace(log, out);
  assert(out["messages"].is<JsonArray>());
  JsonDocument original;
  original["client_id"] = "PRIVATE_ID";
  original["pass"] = "PRIVATE_PASSWORD";
  original["wifi"]["ssid"] = "PRIVATE_NAME";
  original["topic_prefix"] = "PRIVATE_TOPIC";
  original["total_current"] = 0;
  original["a_voltage"] = 230.5;
  original["n_current"] = nullptr;
  original["c_freq"] = "PRIVATE_INSTEAD_OF_NUMBER";
  original["total_act_power"] = -1840;
  for (int i = 0; i < 13; i++) {
    TraceMessage msg;
    msg.route = i==11 ? Route::RPC : Route::NOTIFY_EM;
    msg.method = trace_method(i==11 ? "PRIVATE_METHOD" : "NotifyStatus");
    msg.accepted = i!=10;
    msg.bytes = 417;
    msg.timestamp = 1780000000 + i;
    msg.uptime_s = 400+i;
    if (i!=11)
      capture_fields(msg,original.as<JsonObjectConst>());
    log.append(msg);
    auto json = read_trace(log,out);
    assert(json.find("PRIVATE")==std::string::npos);
  }
  auto rows=out["messages"].as<JsonArrayConst>();
  assert(rows.size()==10 && rows[0]["seq"]==13 && rows[9]["seq"]==4);
  assert(rows[0]["dir"]=="tx" && rows[0]["topic"]=="~/events/rpc");
  assert(rows[0]["method"]=="NotifyStatus" && rows[0]["component"]=="em:0");
  assert(rows[0]["data"]["total_act_power"]==-1840 && rows[0]["data"]["a_voltage"]==230.5);
  assert(rows[0]["data"]["total_current"]==0 && rows[0]["data"]["c_freq"].isNull());
  assert(!rows[0]["data"]["n_current"].isUnbound() && rows[0]["data"]["n_current"].isNull());
  assert(rows[0]["data"]["b_voltage"].isUnbound());
  assert(rows[1]["dir"]=="rx" && rows[1]["method"].isUnbound() && rows[1]["queued"].isUnbound());
  assert(rows[2]["queued"]==false);
  assert(!write_trace(log, 42, 100, [](const char *,size_t) { return false; }));

  TraceMessage max;
  max.seq=UINT32_MAX;
  max.timestamp=max.uptime_s=max.bytes=UINT32_MAX;
  max.route=Route::NOTIFY_EM;
  max.method=trace_method("Shelly.GetDeviceInfo");
  max.error=INT32_MIN;
  for (const char *key : METER_FIELDS)
    original[key]=-std::numeric_limits<float>::max();
  capture_fields(max,original.as<JsonObjectConst>());
  log.append(max);
  read_trace(log,out);
  assert(out["messages"][0]["data"].size()==max.values.size());
  puts("ArduinoJson: 0-10 MQTT rows, newest first, null handling, redaction, send failure and bounds: OK");
}
