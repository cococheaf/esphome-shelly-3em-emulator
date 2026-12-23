#include "shelly_pro_3em_emu.h"
#include "trace_json.h"

#include <cmath>
#include <cctype>
#include <cstring>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <esp_attr.h>
#include <esp_timer.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "esphome/components/api/api_server.h"
#include "esphome/components/logger/logger.h"
#include "esphome/components/wifi/wifi_component.h"
#include "esphome/core/application.h"

namespace esphome::shelly_pro_3em_emu {

static_assert(sizeof(ProMqttSettings) == 424, "Keep the v1 MQTT preference layout compatible");
static constexpr uint32_t SETTINGS_MAGIC = 0x50523345;
static constexpr uint32_t CRASH_MARKER_MAGIC = 0x43523345;
static constexpr const char *FW_ID = "20261223/1.2.1-emu";
static constexpr const char *FW_VERSION = "1.2.1-emu";
static const char *const TAG = "shelly_pro_3em_emu";

struct CrashMarker {
  uint32_t magic;
  char method[40];
  char stage[24];
  uint32_t stack_free;
};

RTC_NOINIT_ATTR static CrashMarker rtc_crash_marker;
static CrashMarker previous_crash_marker{};
static portMUX_TYPE marker_lock = portMUX_INITIALIZER_UNLOCKED;

static void mark_crash_stage(const char *method, const char *stage) {
  const auto free_stack = uxTaskGetStackHighWaterMark(nullptr);
  portENTER_CRITICAL(&marker_lock);
  rtc_crash_marker.magic = 0;
  strlcpy(rtc_crash_marker.method, method, sizeof(rtc_crash_marker.method));
  strlcpy(rtc_crash_marker.stage, stage, sizeof(rtc_crash_marker.stage));
  rtc_crash_marker.stack_free = free_stack;
  rtc_crash_marker.magic = CRASH_MARKER_MAGIC;
  portEXIT_CRITICAL(&marker_lock);
}

static const char *reset_reason_name(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_POWERON: return "power_on";
    case ESP_RST_EXT: return "external";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt_watchdog";
    case ESP_RST_TASK_WDT: return "task_watchdog";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep_sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    case ESP_RST_USB: return "usb";
    case ESP_RST_JTAG: return "jtag";
    case ESP_RST_EFUSE: return "efuse";
    case ESP_RST_PWR_GLITCH: return "power_glitch";
    case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
    default: return "unknown";
  }
}

static void mask_log_strings(JsonVariant value) {
  if (value.is<JsonObject>()) {
    for (JsonPair pair : value.as<JsonObject>())
      mask_log_strings(pair.value());
  } else if (value.is<JsonArray>()) {
    for (JsonVariant item : value.as<JsonArray>())
      mask_log_strings(item);
  } else if (value.is<const char *>()) {
    value.set("[redacted]");
  }
}

static String safe_log_json(JsonVariantConst value) {
  JsonDocument safe;
  safe.set(value);
  mask_log_strings(safe.as<JsonVariant>());
  String json;
  serializeJson(safe, json);
  if (json.length() > 700)
    json = json.substring(0, 700) + "...[truncated]";
  return json;
}

static void log_rpc_payload_debug(const char *channel, const char *direction, const String &method,
                                  const String &json) {
  constexpr size_t CHUNK_SIZE = 150;
  const size_t chunks = (json.length() + CHUNK_SIZE - 1) / CHUNK_SIZE;
  for (size_t i = 0; i < chunks; i++) {
    const String chunk = json.substring(i * CHUNK_SIZE, std::min((i + 1) * CHUNK_SIZE, static_cast<size_t>(json.length())));
    ESP_LOGD(TAG, "RPC %s %s %s %u/%u %s", channel, direction, method.c_str(), static_cast<unsigned>(i + 1),
             static_cast<unsigned>(chunks), chunk.c_str());
  }
}

static void log_rpc_exchange(const char *channel, const String &method, JsonVariantConst input,
                             JsonVariantConst output, int error) {
  if (logger::global_logger == nullptr)
    return;
  const uint8_t level = logger::global_logger->get_log_level();
  if (level != ESPHOME_LOG_LEVEL_WARN && level != ESPHOME_LOG_LEVEL_DEBUG)
    return;
  const String request = method.endsWith(".SetConfig") || method == "Unknown" ? String("[redacted]") :
                         safe_log_json(input);
  const String response = safe_log_json(output);
  if (level == ESPHOME_LOG_LEVEL_WARN) {
    ESP_LOGW(TAG, "RPC %s %s RX %.55s -> TX error=%d %.75s", channel, method.c_str(), request.c_str(), error,
             response.c_str());
  } else {
    log_rpc_payload_debug(channel, "RX", method, request);
    log_rpc_payload_debug(channel, "TX", method, response);
  }
}

static void decode_query_value(char *value) {
  char *write = value;
  for (const char *read = value; *read; read++) {
    if (*read == '%' && std::isxdigit(static_cast<unsigned char>(read[1])) &&
        std::isxdigit(static_cast<unsigned char>(read[2]))) {
      const char hex[] = {read[1], read[2], 0};
      *write++ = static_cast<char>(strtoul(hex, nullptr, 16));
      read += 2;
    } else {
      *write++ = *read == '+' ? ' ' : *read;
    }
  }
  *write = 0;
}

static uint64_t uptime_ms() { return static_cast<uint64_t>(esp_timer_get_time()) / 1000; }
static uint32_t uptime_s() { return static_cast<uint32_t>(uptime_ms() / 1000); }

static void number_or_null(JsonObject obj, const String &key, float value) {
  if (std::isfinite(value))
    obj[key] = value;
  else
    obj[key] = nullptr;
}

void ShellyPro3EMEmu::watch_sensor_(sensor::Sensor *sensor, Sample &sample) {
  if (sensor == nullptr)
    return;
  if (sensor->has_state())
    sample = {sensor->state, uptime_ms()};
  sensor->add_on_state_callback([this, &sample](float state) {
    LockGuard guard(meter_lock_);
    sample = {state, uptime_ms()};
  });
}

MeterSnapshot ShellyPro3EMEmu::snapshot_() const {
  LockGuard guard(meter_lock_);
  return meter_.connected ? meter_ : MeterSnapshot{};
}

void ShellyPro3EMEmu::update_meter_() {
  // Only the ESPHome loop may traverse the API client list. The HTTP task reads a copy.
  const bool subscribed = api::global_api_server != nullptr &&
                          api::global_api_server->is_connected_with_state_subscription();
  const uint64_t now = uptime_ms();
  const auto second = static_cast<uint32_t>(now / 1000);
  if (subscribed == meter_.connected && !history_.due(second))
    return;
  LockGuard guard(meter_lock_);
  meter_.set_connected(subscribed);
  if (!subscribed)
    power_queued_ = false;
  history_.record(second, meter_.ready(now, stale_after_ms_, true) ? meter_.power.value : NAN);
}

esp_err_t ShellyPro3EMEmu::send_history_(httpd_req_t *request) const {
  // Keep the lock off the socket and avoid a second large JSON tree in the HTTP task.
  PowerHistory history;
  {
    LockGuard guard(meter_lock_);
    history = history_;
  }
  httpd_resp_set_type(request, "application/json");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  char chunk[384];
  size_t used = snprintf(chunk, sizeof(chunk),
                         "{\"boot_id\":%lu,\"uptime_s\":%lu,\"end_s\":%lu,\"step_s\":%lu,\"values\":[",
                         static_cast<unsigned long>(boot_id_), static_cast<unsigned long>(uptime_s()),
                         static_cast<unsigned long>(history.end_s()), static_cast<unsigned long>(PowerHistory::STEP_S));
  for (size_t i = 0; i < history.size(); i++) {
    if (sizeof(chunk) - used < 16) {
      if (httpd_resp_send_chunk(request, chunk, used) != ESP_OK)
        return ESP_FAIL;
      used = 0;
    }
    const int32_t watts = history.at(i);
    if (i)
      chunk[used++] = ',';
    if (watts == PowerHistory::GAP) {
      memcpy(chunk + used, "null", 4);
      used += 4;
    } else {
      used += snprintf(chunk + used, sizeof(chunk) - used, "%ld", static_cast<long>(watts));
    }
  }
  chunk[used++] = ']';
  chunk[used++] = '}';
  if (httpd_resp_send_chunk(request, chunk, used) != ESP_OK)
    return ESP_FAIL;
  return httpd_resp_send_chunk(request, nullptr, 0);
}

bool ShellyPro3EMEmu::authorize_action_(httpd_req_t *request) const {
  char supplied[128]{};
  if (action_key_.empty() ||
      httpd_req_get_hdr_value_str(request, "X-Emulator-Key", supplied, sizeof(supplied)) != ESP_OK)
    return false;
  const size_t supplied_len = strlen(supplied);
  unsigned int difference = supplied_len ^ action_key_.size();
  for (size_t i = 0; i < action_key_.size(); i++)
    difference |= static_cast<unsigned char>(action_key_[i]) ^
                  static_cast<unsigned char>(i < supplied_len ? supplied[i] : 0);
  return difference == 0;
}

void ShellyPro3EMEmu::copy_(char *target, size_t size, const String &value) {
  strlcpy(target, value.c_str(), size);
}

String ShellyPro3EMEmu::mac_() const {
  uint8_t bytes[6]{};
  esp_wifi_get_mac(WIFI_IF_STA, bytes);
  char mac[13];
  snprintf(mac, sizeof(mac), "%02X%02X%02X%02X%02X%02X", bytes[0], bytes[1], bytes[2], bytes[3], bytes[4],
           bytes[5]);
  return String(mac);
}

String ShellyPro3EMEmu::id_() const {
  String mac = mac_();
  mac.toLowerCase();
  return "shellypro3em-" + mac;
}

String ShellyPro3EMEmu::prefix_() const {
  return settings_.topic_prefix[0] ? String(settings_.topic_prefix) : id_();
}

void ShellyPro3EMEmu::device_info_(JsonObject out) const {
  out["id"] = id_();
  out["mac"] = mac_();
  out["model"] = "SPEM-003CEBEU";
  out["gen"] = 2;
  out["fw_id"] = FW_ID;
  out["ver"] = FW_VERSION;
  out["app"] = "Pro3EM";
  out["auth_en"] = false;
  out["auth_domain"] = id_();
  out["discoverable"] = true;
  out["profile"] = "triphase";
}

void ShellyPro3EMEmu::em_status_(JsonObject out, const MeterSnapshot &meter) const {
  out["id"] = 0;
  const bool ready = meter.ready(uptime_ms(), stale_after_ms_, pause_on_stale_);
  for (size_t i = 0; i < meter.phases.size(); i++) {
    const auto &phase = meter.phases[i];
    const String prefix("abc"[i]);
    number_or_null(out, prefix + "_voltage", phase.voltage.value);
    number_or_null(out, prefix + "_current", phase.current.value);
    number_or_null(out, prefix + "_act_power", !ready && pause_on_stale_ ? NAN : phase.power.value);
    number_or_null(out, prefix + "_pf", phase.power_factor.value);
    number_or_null(out, prefix + "_aprt_power", phase.voltage.value * phase.current.value);
    number_or_null(out, prefix + "_freq", meter.frequency.value);
    out[prefix + "_errors"].to<JsonArray>();
    out[prefix + "_flags"].to<JsonArray>();
  }
  out["n_current"] = nullptr;
  number_or_null(out, "total_current", meter.current_sum());
  number_or_null(out, "total_act_power", ready ? meter.power.value : NAN);
  number_or_null(out, "total_aprt_power", meter.apparent_sum());
  out["user_calibrated_phase"].to<JsonArray>();
  out["errors"].to<JsonArray>();
}

void ShellyPro3EMEmu::emdata_status_(JsonObject out, const MeterSnapshot &meter) const {
  out["id"] = 0;
  for (size_t i = 0; i < meter.phases.size(); i++) {
    const String prefix("abc"[i]);
    number_or_null(out, prefix + "_total_act_energy", meter.phases[i].import_energy.value);
    number_or_null(out, prefix + "_total_act_ret_energy", meter.phases[i].export_energy.value);
  }
  number_or_null(out, "total_act", meter.import_energy.value);
  number_or_null(out, "total_act_ret", meter.export_energy.value);
}

void ShellyPro3EMEmu::mqtt_config_(JsonObject out) const {
  LockGuard guard(config_lock_);
  out["enable"] = settings_.enabled != 0;
  if (settings_.server[0])
    out["server"] = settings_.server;
  else
    out["server"] = nullptr;
  if (settings_.client_id[0])
    out["client_id"] = settings_.client_id;
  else
    out["client_id"] = nullptr;
  if (settings_.user[0])
    out["user"] = settings_.user;
  else
    out["user"] = nullptr;
  out["ssl_ca"] = nullptr;
  if (settings_.topic_prefix[0])
    out["topic_prefix"] = settings_.topic_prefix;
  else
    out["topic_prefix"] = nullptr;
  out["rpc_ntf"] = settings_.rpc_ntf != 0;
  out["status_ntf"] = settings_.status_ntf != 0;
  out["enable_rpc"] = true;
  out["enable_control"] = true;
}

void ShellyPro3EMEmu::mqtt_status_(JsonObject out) const { out["connected"] = mqtt_online_.load(); }

void ShellyPro3EMEmu::sys_config_(JsonObject out) const {
  JsonObject device = out["device"].to<JsonObject>();
  device["name"] = "Virtueller Shelly Pro 3EM";
  device["mac"] = mac_();
  device["fw_id"] = FW_ID;
  device["eco_mode"] = false;
  device["profile"] = "triphase";
  device["discoverable"] = true;
  device["tls_check_cert_validity_time"] = true;
  device["enhanced_security"] = false;
  JsonObject location = out["location"].to<JsonObject>();
  location["tz"] = "Europe/Vienna";
  location["lat"] = nullptr;
  location["lon"] = nullptr;
  JsonObject debug = out["debug"].to<JsonObject>();
  debug["mqtt"]["enable"] = false;
  debug["websocket"]["enable"] = false;
  debug["udp"]["addr"] = nullptr;
  out["ui_data"].to<JsonObject>();
  JsonObject rpc_udp = out["rpc_udp"].to<JsonObject>();
  rpc_udp["dst_addr"] = nullptr;
  rpc_udp["listen_port"] = nullptr;
  out["sntp"]["server"] = "time.google.com";
  out["cfg_rev"] = 1;
}

void ShellyPro3EMEmu::sys_status_(JsonObject out) const {
  out["mac"] = mac_();
  out["uptime"] = uptime_s();
  out["ram_size"] = heap_caps_get_total_size(MALLOC_CAP_8BIT);
  out["ram_free"] = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  out["restart_required"] = false;
}

void ShellyPro3EMEmu::wifi_status_(JsonObject out) const {
  char ip[network::IP_ADDRESS_BUFFER_SIZE]{};
  wifi::global_wifi_component->wifi_sta_ip_addresses()[0].str_to(ip);
  char ssid[wifi::SSID_BUFFER_SIZE]{};
  wifi::global_wifi_component->wifi_ssid_to(ssid);
  out["sta_ip"] = ip;
  out["status"] = wifi::global_wifi_component->is_connected() ? "got ip" : "disconnected";
  out["ssid"] = ssid;
  out["rssi"] = wifi::global_wifi_component->wifi_rssi();
}

void ShellyPro3EMEmu::wifi_config_(JsonObject out) const {
  JsonObject ap = out["ap"].to<JsonObject>();
  ap["ssid"] = "ShellyPro3EM-" + mac_();
  ap["is_open"] = true;
  ap["enable"] = pairing_active();
  JsonObject sta = out["sta"].to<JsonObject>();
  char ssid[wifi::SSID_BUFFER_SIZE]{};
  wifi::global_wifi_component->wifi_ssid_to(ssid);
  sta["ssid"] = ssid;
  sta["is_open"] = false;
  sta["enable"] = true;
  sta["ipv4mode"] = "dhcp";
  sta["ip"] = nullptr;
  sta["netmask"] = nullptr;
  sta["gw"] = nullptr;
  sta["nameserver"] = nullptr;
}

int ShellyPro3EMEmu::wifi_scan_(JsonObject out) const {
  wifi_scan_config_t scan{};
  scan.show_hidden = false;
  std::vector<wifi_ap_record_t> networks;
  if (esp_wifi_scan_start(&scan, true) == ESP_OK) {
    uint16_t found = 0;
    if (esp_wifi_scan_get_ap_num(&found) == ESP_OK && found > 0) {
      uint16_t count = std::min<uint16_t>(found, 12);
      networks.resize(count);
      if (esp_wifi_scan_get_ap_records(&count, networks.data()) == ESP_OK)
        networks.resize(count);
      else
        networks.clear();
    }
  }
  wifi_ap_record_t connected{};
  if (esp_wifi_sta_get_ap_info(&connected) == ESP_OK) {
    bool found = false;
    for (const auto &network : networks)
      found |= memcmp(network.bssid, connected.bssid, sizeof(connected.bssid)) == 0;
    if (!found)
      networks.insert(networks.begin(), connected);
  }
  JsonArray results = out["results"].to<JsonArray>();
  for (const auto &network : networks) {
    JsonObject item = results.add<JsonObject>();
    item["ssid"] = reinterpret_cast<const char *>(network.ssid);
    char bssid[18];
    snprintf(bssid, sizeof(bssid), "%02x:%02x:%02x:%02x:%02x:%02x", network.bssid[0], network.bssid[1],
             network.bssid[2], network.bssid[3], network.bssid[4], network.bssid[5]);
    item["bssid"] = bssid;
    item["auth"] = static_cast<int>(network.authmode);
    item["channel"] = network.primary;
    item["rssi"] = network.rssi;
  }
  return 0;
}

int ShellyPro3EMEmu::wifi_set_config_(JsonVariantConst config, JsonObject out) {
  if (!config.is<JsonObjectConst>())
    return -32602;
  JsonVariantConst sta = config["sta"];
  if (!sta.isNull()) {
    if (!sta["enable"].isNull() && sta["enable"] == false)
      return -32602;
    if (!sta["ssid"].isNull()) {
      char ssid[wifi::SSID_BUFFER_SIZE]{};
      wifi::global_wifi_component->wifi_ssid_to(ssid);
      if (sta["ssid"].as<String>() != ssid)
        return -32602;
    }
  }
  JsonVariantConst ap = config["ap"];
  if (!ap.isNull()) {
    if (!ap["ssid"].isNull() && ap["ssid"].as<String>() != "ShellyPro3EM-" + mac_())
      return -32602;
    if (!ap["enable"].isNull() && ap["enable"] == false)
      pairing_.close_soon(millis());
  }
  out["restart_required"] = false;
  return 0;
}

void ShellyPro3EMEmu::start_pairing() {
  mark_crash_stage("pairing", "requested");
  pairing_.start(millis());
  last_ap_check_ = 0;
}

void ShellyPro3EMEmu::stop_pairing() {
  pairing_.stop();
}

void ShellyPro3EMEmu::press_factory_reset_button() {
  const uint32_t now = millis();
  if (factory_reset_arm_deadline_ != 0 && static_cast<int32_t>(now - factory_reset_arm_deadline_) < 0) {
    factory_reset_arm_deadline_ = 0;
    factory_reset_pending_ = true;
    return;
  }
  factory_reset_arm_deadline_ = deadline_after(now, 10000);
  ESP_LOGW(TAG, "Factory reset armed; press again within 10 seconds to clear MQTT settings");
}

void ShellyPro3EMEmu::factory_reset_() {
  ProMqttSettings defaults{};
  defaults.magic = SETTINGS_MAGIC;
  {
    LockGuard guard(config_lock_);
    if (!preference_.save(&defaults) || !global_preferences->sync()) {
      ESP_LOGE(TAG, "Factory reset failed: could not persist default settings");
      return;
    }
    settings_ = defaults;
  }
  apply_broker_();
  start_pairing();
  ESP_LOGW(TAG, "Factory reset complete: MQTT settings cleared; ESPHome Wi-Fi and API retained");
}

void ShellyPro3EMEmu::update_pairing_() {
  const uint32_t now = millis();
  if (!pairing_active()) {
    if (ap_mode_enabled_ && esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK) {
      ap_mode_enabled_ = false;
      pairing_ap_started_ = false;
    }
    return;
  }
  if (!wifi::global_wifi_component->is_connected() ||
      (last_ap_check_ != 0 && now - last_ap_check_ < 5000))
    return;
  last_ap_check_ = now;
  wifi_mode_t mode = WIFI_MODE_NULL;
  if (esp_wifi_get_mode(&mode) != ESP_OK)
    return;
  if (pairing_ap_started_ && mode == WIFI_MODE_APSTA)
    return;
  pairing_ap_started_ = false;
  if (ap_netif_ == nullptr)
    ap_netif_ = esp_netif_create_default_wifi_ap();
  if (ap_netif_ == nullptr) {
    ESP_LOGE(TAG, "Could not create pairing AP interface");
    return;
  }
  if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK)
    return;
  ap_mode_enabled_ = true;
  wifi_config_t config{};
  const String ssid = "ShellyPro3EM-" + mac_();
  strlcpy(reinterpret_cast<char *>(config.ap.ssid), ssid.c_str(), sizeof(config.ap.ssid));
  config.ap.ssid_len = ssid.length();
  config.ap.authmode = WIFI_AUTH_OPEN;
  config.ap.max_connection = 4;
  uint8_t channel = 1;
  wifi_second_chan_t secondary;
  if (esp_wifi_get_channel(&channel, &secondary) != ESP_OK || channel == 0)
    channel = 1;
  config.ap.channel = channel;
  config.ap.beacon_interval = 100;
  if (esp_wifi_set_config(WIFI_IF_AP, &config) != ESP_OK)
    return;
  esp_netif_ip_info_t ip{};
  ip.ip.addr = ESP_IP4TOADDR(192, 168, 33, 1);
  ip.gw = ip.ip;
  ip.netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0);
  const esp_err_t stop = esp_netif_dhcps_stop(ap_netif_);
  if (stop != ESP_OK && stop != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED)
    return;
  if (esp_netif_set_ip_info(ap_netif_, &ip) != ESP_OK || esp_netif_dhcps_start(ap_netif_) != ESP_OK)
    return;
  pairing_ap_started_ = true;
  mark_crash_stage("pairing", "ap_active");
  ESP_LOGI(TAG, "Pairing AP active at 192.168.33.1");
}

String ShellyPro3EMEmu::dashboard_json_() const {
  JsonDocument doc;
  doc["model"] = "Shelly Pro 3EM Gen2";
  doc["id"] = id_();
  const MeterSnapshot meter = snapshot_();
  const uint64_t now = uptime_ms();
  const auto seconds = static_cast<uint32_t>(now / 1000);
  doc["firmware"] = FW_VERSION;
  doc["boot_id"] = boot_id_;
  doc["ha_connected"] = meter.connected;
  doc["measurements_ready"] = meter.ready(now, stale_after_ms_, pause_on_stale_);
  doc["measurement_stale"] = meter.power.outdated(now, stale_after_ms_);
  doc["frequency_configured"] = frequency_ != nullptr;
  doc["stale_after_s"] = stale_after_ms_ / 1000;
  const bool wifi_connected = wifi::global_wifi_component != nullptr &&
                              wifi::global_wifi_component->is_connected();
  doc["wifi_connected"] = wifi_connected;
  if (wifi_connected) {
    char ip[network::IP_ADDRESS_BUFFER_SIZE]{};
    wifi::global_wifi_component->wifi_sta_ip_addresses()[0].str_to(ip);
    doc["wifi_ip"] = ip;
    doc["wifi_rssi"] = wifi::global_wifi_component->wifi_rssi();
  } else {
    doc["wifi_ip"] = nullptr;
    doc["wifi_rssi"] = nullptr;
  }
  const uint32_t remaining_ms = pairing_remaining_ms_();
  doc["mqtt_connected"] = mqtt_online_.load();
  doc["pairing_active"] = remaining_ms != 0;
  doc["pairing_remaining_s"] = (remaining_ms + 999) / 1000;
  doc["reset_reason"] = reset_reason_name(esp_reset_reason());
  doc["pairing_ssid"] = remaining_ms ? "ShellyPro3EM-" + mac_() : "";
  wifi_mode_t mode = WIFI_MODE_NULL;
  esp_wifi_get_mode(&mode);
  JsonObject diagnostic = doc["diagnostic"].to<JsonObject>();
  {
    LockGuard guard(config_lock_);
    doc["mqtt_enabled"] = settings_.enabled != 0;
    doc["mqtt_server"] = String(settings_.server);
    diagnostic["rpc_ntf"] = settings_.rpc_ntf != 0;
    diagnostic["status_ntf"] = settings_.status_ntf != 0;
  }
  diagnostic["ap_running"] = pairing_ap_started_.load() && mode == WIFI_MODE_APSTA;
  diagnostic["clock_valid"] = clock_valid_.load();
  diagnostic["pause_on_stale"] = pause_on_stale_;
  diagnostic["free_heap"] = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  diagnostic["min_free_heap"] = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
  diagnostic["broker_connections"] = broker_connections_.load();
  diagnostic["power_queue_failed"] = power_queue_failed_.load();
  const auto queue_age = [&](const char *name, bool queued, uint32_t then) {
    if (queued)
      diagnostic[name] = seconds < then ? 0 : seconds - then;
    else
      diagnostic[name] = nullptr;
  };
  queue_age("power_queue_age_s", power_queued_.load(), last_power_queue_s_.load());
  queue_age("status_queue_age_s", status_publish_successes_.load() != 0, last_status_publish_uptime_s_.load());
  diagnostic["publish_interval_ms"] = publish_interval_ms_;
  diagnostic["status_publish_successes"] = status_publish_successes_.load();
  diagnostic["status_publish_failures"] = status_publish_failures_.load();
  diagnostic["last_status_publish_uptime_s"] = last_status_publish_uptime_s_.load();
  diagnostic["announce_publish_successes"] = announce_publish_successes_.load();
  diagnostic["notification_publish_successes"] = notification_publish_successes_.load();
  diagnostic["notification_publish_failures"] = notification_publish_failures_.load();
  diagnostic["mqtt_rpc_received"] = mqtt_rpc_received_.load();
  diagnostic["mqtt_control_received"] = mqtt_control_received_.load();
  if (previous_crash_marker.magic == CRASH_MARKER_MAGIC) {
    diagnostic["previous_method"] = previous_crash_marker.method;
    diagnostic["previous_stage"] = previous_crash_marker.stage;
    diagnostic["previous_stack_free"] = previous_crash_marker.stack_free;
  }
  esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (ap != nullptr && mode == WIFI_MODE_APSTA) {
    esp_netif_ip_info_t ip{};
    if (esp_netif_get_ip_info(ap, &ip) == ESP_OK) {
      char address[16];
      snprintf(address, sizeof(address), IPSTR, IP2STR(&ip.ip));
      diagnostic["ap_ip"] = address;
    }
    esp_netif_dhcp_status_t dhcp{};
    if (esp_netif_dhcps_get_status(ap, &dhcp) == ESP_OK)
      diagnostic["dhcp_running"] = dhcp == ESP_NETIF_DHCP_STARTED;
    wifi_sta_list_t clients{};
    if (esp_wifi_ap_get_sta_list(&clients) == ESP_OK)
      diagnostic["ap_clients"] = clients.num;
  }
  JsonArray requests = diagnostic["recent_requests"].to<JsonArray>();
  const size_t count = std::min(request_count_, recent_requests_.size());
  for (size_t i = 0; i < count; i++) {
    const auto &entry = recent_requests_[(request_head_ + recent_requests_.size() - count + i) % recent_requests_.size()];
    JsonObject item = requests.add<JsonObject>();
    item["path"] = entry.path;
    if (entry.method[0])
      item["method"] = entry.method;
    item["error"] = entry.error;
    item["count"] = entry.count;
    item["uptime_s"] = entry.uptime_s;
  }
  doc["uptime_s"] = seconds;
  auto reading = [&](JsonObject obj, const char *name, const char *age_key, const Sample &sample) {
    number_or_null(obj, name, sample.value);
    if (sample.valid())
      obj[age_key] = static_cast<uint32_t>(sample.age_ms(now) / 1000);
    else
      obj[age_key] = nullptr;
  };
  JsonObject root = doc.as<JsonObject>();
  reading(root, "power", "power_age_s", meter.power);
  reading(root, "frequency", "frequency_age_s", meter.frequency);
  reading(root, "import_wh", "import_age_s", meter.import_energy);
  reading(root, "export_wh", "export_age_s", meter.export_energy);
  JsonArray phases = doc["phases"].to<JsonArray>();
  for (const auto &phase : meter.phases) {
    JsonObject item = phases.add<JsonObject>();
    reading(item, "power", "power_age_s", phase.power);
    reading(item, "voltage", "voltage_age_s", phase.voltage);
    reading(item, "current", "current_age_s", phase.current);
    reading(item, "pf", "pf_age_s", phase.power_factor);
    reading(item, "import_wh", "import_age_s", phase.import_energy);
    reading(item, "export_wh", "export_age_s", phase.export_energy);
  }
  String body;
  serializeJson(doc, body);
  return body;
}

void ShellyPro3EMEmu::record_request_(const String &path, const String &method, int error) {
  const size_t count = std::min(request_count_, recent_requests_.size());
  for (size_t i = 0; i < count; i++) {
    DiagnosticEntry &existing = recent_requests_[i];
    if (path == existing.path && method == existing.method && error == existing.error) {
      existing.count++;
      existing.uptime_s = uptime_s();
      return;
    }
  }
  DiagnosticEntry &entry = recent_requests_[request_head_];
  copy_(entry.path, sizeof(entry.path), path);
  copy_(entry.method, sizeof(entry.method), method);
  entry.error = error;
  entry.count = 1;
  entry.uptime_s = uptime_s();
  request_head_ = (request_head_ + 1) % recent_requests_.size();
  request_count_++;
}

void ShellyPro3EMEmu::record_mqtt_(Route route, bool accepted, size_t length, const char *method,
                                     JsonObjectConst data, int error) {
  TraceMessage message;
  message.route = route;
  message.accepted = accepted;
  message.bytes = length;
  message.uptime_s = uptime_s();
  message.error = error;
  if (clock_ != nullptr) {
    const auto now = clock_->now();
    if (now.is_valid())
      message.timestamp = now.timestamp;
  }
  message.method = trace_method(method);
  capture_fields(message, data);
  LockGuard guard(trace_lock_);
  trace_.append(message);
}

esp_err_t ShellyPro3EMEmu::send_mqtt_(httpd_req_t *request) const {
  // A fixed snapshot keeps ordering stable while the loop sends the next reading.
  MqttTrace snapshot;
  {
    LockGuard guard(trace_lock_);
    snapshot = trace_;
  }
  httpd_resp_set_type(request, "application/json");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  if (!write_trace(snapshot, boot_id_, uptime_s(), [request](const char *chunk, size_t size) {
        return httpd_resp_send_chunk(request, chunk, size) == ESP_OK;
      }))
    return ESP_FAIL;
  return httpd_resp_send_chunk(request, nullptr, 0);
}

void ShellyPro3EMEmu::apply_broker_() {
  mqtt_online_ = false;
  was_connected_ = false;
  power_queued_ = false;
  power_queue_failed_ = false;
  broker_->disable();
  for (auto &topic : subscribed_topics_) {
    if (!topic.empty()) {
      broker_->unsubscribe(topic);
      topic.clear();
    }
  }
  if (!settings_.enabled || !settings_.server[0])
    return;
  std::string server(settings_.server);
  uint16_t port = 1883;
  const auto separator = server.rfind(':');
  if (separator != std::string::npos) {
    const int parsed = atoi(server.c_str() + separator + 1);
    if (parsed > 0 && parsed <= 65535) {
      port = parsed;
      server.resize(separator);
    }
  }
  broker_->set_broker_address(server);
  broker_->set_broker_port(port);
  broker_->set_username(settings_.user);
  broker_->set_password(settings_.password);
  broker_->set_client_id(settings_.client_id[0] ? settings_.client_id : id_().c_str());
  broker_->set_last_will(mqtt::MQTTMessage{std::string(prefix_().c_str()) + "/online", "false", 0, true});
  broker_->set_birth_message(mqtt::MQTTMessage{std::string(prefix_().c_str()) + "/online", "true", 0, true});
  subscribed_topics_[0] = std::string(prefix_().c_str()) + "/rpc";
  broker_->subscribe(subscribed_topics_[0], [this](const std::string &, const std::string &payload) {
    mqtt_rpc_received_++;
    JsonDocument request;
    if (payload.size() > 4096 || deserializeJson(request, payload) != DeserializationError::Ok) {
      record_mqtt_(Route::RPC, false, payload.size(), nullptr, {}, -32700);
      return;
    }
    const char *method = request["method"] | "";
    record_mqtt_(Route::RPC, true, payload.size(), method);
    rpc_frame_(request.as<JsonVariantConst>(), false);
  });
  subscribed_topics_[1] = std::string(prefix_().c_str()) + "/command";
  subscribed_topics_[2] = "shellies/command";
  auto control = [this](const std::string &topic, const std::string &command) {
    mqtt_control_received_++;
    record_mqtt_(topic == "shellies/command" ? Route::BROADCAST : Route::COMMAND, true, command.size(),
                 command.c_str());
    if (command == "announce")
      publish_announce_(true);
    else if (command == "status_update")
      publish_full_status_();
  };
  broker_->subscribe(subscribed_topics_[1], control);
  broker_->subscribe(subscribed_topics_[2], control);
  broker_->enable();
}

void ShellyPro3EMEmu::publish_announce_(bool broadcast) {
  JsonDocument announce;
  device_info_(announce.to<JsonObject>());
  String payload;
  serializeJson(announce, payload);
  const bool accepted = broker_->publish(std::string(prefix_().c_str()) + "/announce", payload.c_str(), payload.length(), 1, false);
  record_mqtt_(Route::ANNOUNCE, accepted, payload.length(), "announce");
  if (accepted)
    announce_publish_successes_++;
  if (broadcast) {
    const bool queued = broker_->publish("shellies/announce", payload.c_str(), payload.length(), 1, false);
    record_mqtt_(Route::GLOBAL_ANNOUNCE, queued, payload.length(), "announce");
  }
}

void ShellyPro3EMEmu::publish_full_status_() {
  JsonDocument status;
  JsonObject out = status.to<JsonObject>();
  sys_status_(out["sys"].to<JsonObject>());
  wifi_status_(out["wifi"].to<JsonObject>());
  mqtt_status_(out["mqtt"].to<JsonObject>());
  const auto meter = snapshot_();
  em_status_(out["em:0"].to<JsonObject>(), meter);
  emdata_status_(out["emdata:0"].to<JsonObject>(), meter);
  String payload;
  serializeJson(status, payload);
  const bool queued = broker_->publish(std::string(prefix_().c_str()) + "/status", payload.c_str(), payload.length(), 1, false);
  record_mqtt_(Route::FULL, queued, payload.length(), "status_update", out["em:0"].as<JsonObjectConst>());
  publish_status_(meter);
}

int ShellyPro3EMEmu::mqtt_set_config_(JsonVariantConst config, JsonObject out) {
  mark_crash_stage("Mqtt.SetConfig", "validate");
  if (!config.is<JsonObjectConst>())
    return -32602;
  if (!config["ssl_ca"].isNull())
    return -32000;
  // HTTP owns the request. The main loop owns NVS and the MQTT client.
  {
    LockGuard guard(config_lock_);
    if (commit_ != Commit::IDLE || factory_reset_pending_.load())
      return -32603;
    ProMqttSettings next = settings_;
    auto read_text = [&](const char *name, auto &destination) -> bool {
      auto value = config[name];
      if (value.isNull())
        return true;
      if (!value.is<const char *>())
        return false;
      const auto str = value.as<JsonString>();
      if (str.size() >= sizeof(destination) || str.size() != strlen(str.c_str()))
        return false;
      memset(destination, 0, sizeof(destination));
      memcpy(destination, str.c_str(), str.size());
      return true;
    };
    if (!read_text("server", next.server) || !read_text("user", next.user) || !read_text("pass", next.password) ||
        !read_text("client_id", next.client_id) || !read_text("topic_prefix", next.topic_prefix))
      return -32602;
    if (!config["enable"].isNull())
      next.enabled = config["enable"].as<bool>();
    if (!config["rpc_ntf"].isNull())
      next.rpc_ntf = config["rpc_ntf"].as<bool>();
    if (!config["status_ntf"].isNull())
      next.status_ntf = config["status_ntf"].as<bool>();
    if ((next.enabled && !next.server[0]) || strpbrk(next.server, " /@\r\n\t") ||
        strpbrk(next.topic_prefix, "+#\r\n"))
      return -32602;
    if (const char *colon = strchr(next.server, ':')) {
      char *end = nullptr;
      const auto port = strtol(colon + 1, &end, 10);
      if (colon == next.server || *end != 0 || port < 1 || port > 65535)
        return -32602;
    }
    // A changed destination must never inherit credentials from the previous broker.
    if (strcmp(next.server, settings_.server) != 0) {
      if (config["pass"].isNull())
        memset(next.password, 0, sizeof(next.password));
      if (config["user"].isNull())
        memset(next.user, 0, sizeof(next.user));
    }
    proposed_ = next;
    commit_ = Commit::WAITING;
  }
  const uint32_t started = millis();
  for (;;) {
    vTaskDelay(1);
    LockGuard guard(config_lock_);
    if (commit_ == Commit::WAITING && millis() - started < 1500)
      continue;
    const bool saved = commit_ == Commit::DONE;
    commit_ = Commit::IDLE;
    proposed_ = ProMqttSettings{};
    if (!saved)
      return -32603;
    out["restart_required"] = true;
    return 0;
  }
}

void ShellyPro3EMEmu::commit_config_() {
  LockGuard guard(config_lock_);
  if (commit_ != Commit::WAITING)
    return;
  commit_ = Commit::FAILED;
  if (!pairing_active() || factory_reset_pending_.load())
    return;
  if (memcmp(&proposed_, &settings_, sizeof(settings_)) != 0) {
    if (!preference_.save(&proposed_) || !global_preferences->sync()) {
      ESP_LOGE(TAG, "Failed to persist MQTT settings");
      return;
    }
    settings_ = proposed_;
    mqtt_apply_after_ = deadline_after(millis(), 500);
  }
  commit_ = Commit::DONE;
}

int ShellyPro3EMEmu::dispatch_(const String &method, JsonVariantConst params, JsonObject out, bool local) {
  if (!rpc_allowed(method.c_str(), local, pairing_active() && pairing_ap_started_.load()))
    return -32001;
  if (method == "Shelly.GetDeviceInfo") {
    device_info_(out);
  } else if (method == "Shelly.GetStatus") {
    sys_status_(out["sys"].to<JsonObject>());
    wifi_status_(out["wifi"].to<JsonObject>());
    mqtt_status_(out["mqtt"].to<JsonObject>());
    const auto meter = snapshot_();
    em_status_(out["em:0"].to<JsonObject>(), meter);
    emdata_status_(out["emdata:0"].to<JsonObject>(), meter);
  } else if (method == "Shelly.GetConfig") {
    mqtt_config_(out["mqtt"].to<JsonObject>());
    sys_config_(out["sys"].to<JsonObject>());
    wifi_config_(out["wifi"].to<JsonObject>());
  } else if (method == "Shelly.ListMethods") {
    JsonArray methods = out["methods"].to<JsonArray>();
    for (const char *method_name : METHODS)
      methods.add(method_name);
  } else if (method == "Shelly.ListProfiles") {
    out["profiles"].to<JsonArray>().add("triphase");
  } else if (method == "Shelly.GetComponents") {
    // The emulator has no dynamic components. HA requests this during discovery.
    out["components"].to<JsonArray>();
    out["cfg_rev"] = 1;
    out["offset"] = params["offset"] | 0;
    out["total"] = 0;
  } else if (method == "Shelly.Reboot") {
    reboot_after_ = deadline_after(millis(), 750);
  } else if (method == "EM.GetStatus" || method == "EMData.GetStatus" || method == "EM.GetConfig") {
    if (!params["id"].isNull() && params["id"].as<int>() != 0)
      return -32602;
    if (method == "EM.GetStatus") {
      em_status_(out, snapshot_());
    } else if (method == "EMData.GetStatus") {
      emdata_status_(out, snapshot_());
    } else {
      out["id"] = 0;
      out["name"] = nullptr;
      out["blink_mode_selector"] = "active_energy";
      out["phase_selector"] = "all";
      out["monitor_phase_sequence"] = false;
      out["ct_type"] = "120A";
    }
  } else if (method == "Mqtt.GetStatus" || method == "MQTT.GetStatus") {
    mqtt_status_(out);
  } else if (method == "Mqtt.GetConfig" || method == "MQTT.GetConfig") {
    mqtt_config_(out);
  } else if (method == "Mqtt.SetConfig" || method == "MQTT.SetConfig") {
    return mqtt_set_config_(params["config"], out);
  } else if (method == "Sys.GetStatus") {
    sys_status_(out);
  } else if (method == "Sys.GetConfig") {
    sys_config_(out);
  } else if (method == "Wifi.GetStatus" || method == "WiFi.GetStatus") {
    wifi_status_(out);
  } else if (method == "Wifi.GetConfig" || method == "WiFi.GetConfig") {
    wifi_config_(out);
  } else if (method == "Wifi.SetConfig" || method == "WiFi.SetConfig") {
    return wifi_set_config_(params["config"], out);
  } else if (method == "Wifi.Scan" || method == "WiFi.Scan") {
    return wifi_scan_(out);
  } else {
    return -32601;
  }
  return 0;
}

String ShellyPro3EMEmu::rpc_frame_(JsonVariantConst frame, bool track_http) {
  JsonDocument response;
  response["id"] = frame["id"];
  response["src"] = id_();
  if (!frame["src"].isNull())
    response["dst"] = frame["src"];
  JsonObject result = response["result"].to<JsonObject>();
  const char *name = known_method(frame["method"] | "");
  const String method = name ? name : "Unknown";
  mark_crash_stage(method.c_str(), "dispatch");
  const int error = dispatch_(method, frame["params"], result, track_http);
  mark_crash_stage(method.c_str(), "result");
  if (track_http)
    record_request_("RPC", method, error);
  if (error) {
    response.remove("result");
    JsonObject fault = response["error"].to<JsonObject>();
    fault["code"] = error;
    fault["message"] = error == -32601 ? "Method not found" : error == -32602 ? "Invalid params" :
                       error == -32001 ? "Local pairing required" : error == -32603 ? "Configuration not saved" :
                       "Unsupported setting";
  }
  log_rpc_exchange(track_http ? "HTTP/WS" : "MQTT", method, frame["params"], response.as<JsonVariantConst>(), error);
  mark_crash_stage(method.c_str(), "serialize");
  String body;
  serializeJson(response, body);
  if (!track_http) {
    const char *source = frame["src"] | "";
    if (source[0] && strlen(source) <= 256 && !strpbrk(source, "+#")) {
      const bool queued = broker_->publish(std::string(source) + "/rpc", body.c_str(), body.length(), 1, false);
      const auto data = response["result"].as<JsonObjectConst>();
      record_mqtt_(Route::REPLY, queued, body.length(), method.c_str(),
                   method == "Shelly.GetStatus" ? data["em:0"].as<JsonObjectConst>() : data, error);
    }
  }
  return body;
}

String ShellyPro3EMEmu::rpc_direct_(const String &requested, JsonVariantConst params) {
  const char *name = known_method(requested.c_str());
  const String method = name ? name : "Unknown";
  JsonDocument response;
  JsonObject out = response.to<JsonObject>();
  mark_crash_stage(method.c_str(), "dispatch");
  const int error = dispatch_(method, params, out, true);
  mark_crash_stage(method.c_str(), "result");
  record_request_("RPC", method, error);
  if (error) {
    response.clear();
    response["code"] = error;
    response["message"] = error == -32601 ? "Method not found" : error == -32602 ? "Invalid params" :
                       error == -32001 ? "Local pairing required" : error == -32603 ? "Configuration not saved" :
                       "Unsupported setting";
  }
  log_rpc_exchange("HTTP", method, params, response.as<JsonVariantConst>(), error);
  mark_crash_stage(method.c_str(), "serialize");
  String body;
  serializeJson(response, body);
  return body;
}

esp_err_t ShellyPro3EMEmu::send_json_(httpd_req_t *request, const String &body) {
  httpd_resp_set_type(request, "application/json");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_send(request, body.c_str(), body.length());
}

esp_err_t ShellyPro3EMEmu::get_handler_(httpd_req_t *request) {
  return static_cast<ShellyPro3EMEmu *>(request->user_ctx)->handle_get_(request);
}

esp_err_t ShellyPro3EMEmu::post_handler_(httpd_req_t *request) {
  return static_cast<ShellyPro3EMEmu *>(request->user_ctx)->handle_post_(request);
}

esp_err_t ShellyPro3EMEmu::websocket_handler_(httpd_req_t *request) {
  return static_cast<ShellyPro3EMEmu *>(request->user_ctx)->handle_websocket_(request);
}

esp_err_t ShellyPro3EMEmu::not_found_handler_(httpd_req_t *request) {
  auto *self = static_cast<ShellyPro3EMEmu *>(request->user_ctx);
  self->record_request_("Unknown", request->method == HTTP_POST ? "POST" : "GET", 404);
  httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "Not found");
  return ESP_OK;
}

esp_err_t ShellyPro3EMEmu::handle_get_(httpd_req_t *request) {
  String uri(request->uri);
  const int query_start = uri.indexOf('?');
  if (query_start >= 0)
    uri.remove(query_start);
  if (uri == "/emu/mqtt")
    return send_mqtt_(request);
  if (uri == "/emu/history")
    return send_history_(request);
  if (uri == "/") {
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(request, "Cache-Control", "no-cache");
    const esp_err_t frame_header = frame_policy_ != nullptr
        ? httpd_resp_set_hdr(request, "Content-Security-Policy", frame_policy_)
        : httpd_resp_set_hdr(request, "X-Frame-Options", "SAMEORIGIN");
    if (frame_header != ESP_OK)
      return frame_header;
    return httpd_resp_send(request, reinterpret_cast<const char *>(page_), page_size_);
  }
  if (uri == "/emu/status")
    return send_json_(request, dashboard_json_());
  if (uri == "/shelly") {
    record_request_(uri, "GET", 0);
    JsonDocument response;
    device_info_(response.to<JsonObject>());
    String body;
    serializeJson(response, body);
    return send_json_(request, body);
  }
  JsonDocument params;
  const size_t query_length = httpd_req_get_url_query_len(request);
  if (query_length > 0 && query_length < 2048) {
    std::vector<char> query(query_length + 1);
    if (httpd_req_get_url_query_str(request, query.data(), query.size()) == ESP_OK) {
      char value[1024];
      if (httpd_query_key_value(query.data(), "id", value, sizeof(value)) == ESP_OK)
        params["id"] = atoi(value);
      if (httpd_query_key_value(query.data(), "config", value, sizeof(value)) == ESP_OK) {
        decode_query_value(value);
        deserializeJson(params["config"], value);
      }
    }
  }
  return send_json_(request, rpc_direct_(uri.substring(5), params.as<JsonVariantConst>()));
}

esp_err_t ShellyPro3EMEmu::handle_post_(httpd_req_t *request) {
  String uri(request->uri);
  const int query_start = uri.indexOf('?');
  if (query_start >= 0)
    uri.remove(query_start);
  if (uri.startsWith("/emu/"))
    record_request_(uri, "POST", 0);
  if (uri.startsWith("/emu/") && !authorize_action_(request)) {
    httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Invalid emulator action key");
    return ESP_OK;
  }
  if (uri == "/emu/pairing") {
    char action[8]{};
    if (httpd_req_get_hdr_value_str(request, "X-Emulator-Action", action, sizeof(action)) != ESP_OK ||
        (strcmp(action, "pair") != 0 && strcmp(action, "stop") != 0)) {
      httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Action header required");
      return ESP_OK;
    }
    if (strcmp(action, "pair") == 0)
      start_pairing();
    else
      stop_pairing();
    return send_json_(request, "{\"accepted\":true}");
  }
  if (uri == "/emu/reboot") {
    char action[8]{};
    if (httpd_req_get_hdr_value_str(request, "X-Emulator-Action", action, sizeof(action)) != ESP_OK ||
        strcmp(action, "reboot") != 0) {
      httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Action header required");
      return ESP_OK;
    }
    reboot_after_ = deadline_after(millis(), 750);
    return send_json_(request, "{\"accepted\":true}");
  }
  if (request->content_len == 0 || request->content_len > 4096) {
    httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid JSON body");
    return ESP_FAIL;
  }
  std::vector<char> body(request->content_len + 1);
  size_t received = 0;
  while (received < request->content_len) {
    const int count = httpd_req_recv(request, body.data() + received, request->content_len - received);
    if (count <= 0)
      return ESP_FAIL;
    received += count;
  }
  JsonDocument json;
  if (deserializeJson(json, body.data(), received) != DeserializationError::Ok) {
    httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid JSON body");
    return ESP_FAIL;
  }
  if (uri == "/emu/factory-reset") {
    char action[16]{};
    if (httpd_req_get_hdr_value_str(request, "X-Emulator-Action", action, sizeof(action)) != ESP_OK ||
        strcmp(action, "factory-reset") != 0 || json["confirm"] != "RESET") {
      httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Confirmation required");
      return ESP_OK;
    }
    factory_reset_pending_ = true;
    return send_json_(request, "{\"accepted\":true}");
  }
  if (uri == "/rpc")
    return send_json_(request, rpc_frame_(json.as<JsonVariantConst>()));
  return send_json_(request, rpc_direct_(uri.substring(5), json.as<JsonVariantConst>()));
}

esp_err_t ShellyPro3EMEmu::handle_websocket_(httpd_req_t *request) {
  httpd_ws_frame_t frame{};
  if (request->method == HTTP_GET)
    return ESP_OK;  // HTTP upgrade; the first WebSocket data frame follows separately.
  if (httpd_ws_recv_frame(request, &frame, 0) != ESP_OK || frame.len > 4096)
    return ESP_FAIL;
  if (frame.len == 0)
    return ESP_OK;
  std::vector<uint8_t> body(frame.len + 1);
  frame.payload = body.data();
  if (httpd_ws_recv_frame(request, &frame, frame.len) != ESP_OK)
    return ESP_FAIL;
  if (frame.type != HTTPD_WS_TYPE_TEXT)
    return ESP_OK;
  JsonDocument json;
  if (deserializeJson(json, body.data(), frame.len) != DeserializationError::Ok)
    return ESP_FAIL;
  String reply = rpc_frame_(json.as<JsonVariantConst>());
  httpd_ws_frame_t response{};
  response.type = HTTPD_WS_TYPE_TEXT;
  response.payload = reinterpret_cast<uint8_t *>(reply.begin());
  response.len = reply.length();
  return httpd_ws_send_frame(request, &response);
}

void ShellyPro3EMEmu::setup() {
  boot_id_ = esp_random();
  watch_sensor_(total_power_, meter_.power);
  watch_sensor_(import_energy_, meter_.import_energy);
  watch_sensor_(export_energy_, meter_.export_energy);
  watch_sensor_(frequency_, meter_.frequency);
  for (size_t i = 0; i < phases_.size(); i++) {
    const auto &source = phases_[i];
    auto &sample = meter_.phases[i];
    watch_sensor_(source.voltage, sample.voltage);
    watch_sensor_(source.current, sample.current);
    watch_sensor_(source.power, sample.power);
    watch_sensor_(source.power_factor, sample.power_factor);
    watch_sensor_(source.import_energy, sample.import_energy);
    watch_sensor_(source.export_energy, sample.export_energy);
  }
  update_meter_();
  ESP_LOGI(TAG, "Previous reset reason: %s", reset_reason_name(esp_reset_reason()));
  if (rtc_crash_marker.magic == CRASH_MARKER_MAGIC) {
    previous_crash_marker = rtc_crash_marker;
    previous_crash_marker.method[sizeof(previous_crash_marker.method) - 1] = 0;
    previous_crash_marker.stage[sizeof(previous_crash_marker.stage) - 1] = 0;
    ESP_LOGW(TAG, "Previous step: %s / %s, HTTP stack free %u", previous_crash_marker.method,
             previous_crash_marker.stage, static_cast<unsigned>(previous_crash_marker.stack_free));
  }
  mark_crash_stage("boot", "setup");
  preference_ = global_preferences->make_preference<ProMqttSettings>(SETTINGS_MAGIC);
  if (!preference_.load(&settings_) || settings_.magic != SETTINGS_MAGIC) {
    settings_ = ProMqttSettings{};
    settings_.magic = SETTINGS_MAGIC;
  }
  settings_.server[sizeof(settings_.server) - 1] = 0;
  settings_.user[sizeof(settings_.user) - 1] = 0;
  settings_.password[sizeof(settings_.password) - 1] = 0;
  settings_.client_id[sizeof(settings_.client_id) - 1] = 0;
  settings_.topic_prefix[sizeof(settings_.topic_prefix) - 1] = 0;
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.max_open_sockets = 4;
  config.stack_size = 8192;
  config.lru_purge_enable = true;
  config.max_uri_handlers = 14;
  config.uri_match_fn = httpd_uri_match_wildcard;
  if (httpd_start(&server_, &config) != ESP_OK) {
    mark_failed();
    return;
  }
  httpd_uri_t index{"/", HTTP_GET, get_handler_, this, false, false, nullptr};
  httpd_uri_t status{"/emu/status", HTTP_GET, get_handler_, this, false, false, nullptr};
  httpd_uri_t traffic{"/emu/mqtt", HTTP_GET, get_handler_, this, false, false, nullptr};
  httpd_uri_t history{"/emu/history", HTTP_GET, get_handler_, this, false, false, nullptr};
  httpd_uri_t pairing{"/emu/pairing", HTTP_POST, post_handler_, this, false, false, nullptr};
  httpd_uri_t reboot{"/emu/reboot", HTTP_POST, post_handler_, this, false, false, nullptr};
  httpd_uri_t factory_reset{"/emu/factory-reset", HTTP_POST, post_handler_, this, false, false, nullptr};
  httpd_uri_t shelly{"/shelly", HTTP_GET, get_handler_, this, false, false, nullptr};
  httpd_uri_t rpc_post{"/rpc", HTTP_POST, post_handler_, this, false, false, nullptr};
  httpd_uri_t rpc_ws{"/rpc", HTTP_GET, websocket_handler_, this, true, false, nullptr};
  httpd_uri_t direct_get{"/rpc/*", HTTP_GET, get_handler_, this, false, false, nullptr};
  httpd_uri_t direct_post{"/rpc/*", HTTP_POST, post_handler_, this, false, false, nullptr};
  httpd_uri_t unknown_get{"/*", HTTP_GET, not_found_handler_, this, false, false, nullptr};
  httpd_uri_t unknown_post{"/*", HTTP_POST, not_found_handler_, this, false, false, nullptr};
  for (const auto *handler : {&index, &status, &history, &traffic, &pairing, &reboot, &factory_reset, &shelly,
                              &rpc_post, &rpc_ws, &direct_get, &direct_post, &unknown_get, &unknown_post}) {
    if (httpd_register_uri_handler(server_, handler) != ESP_OK) {
      ESP_LOGE(TAG, "Failed to register HTTP route %s", handler->uri);
      httpd_stop(server_);
      server_ = nullptr;
      mark_failed();
      return;
    }
  }
  initial_broker_apply_pending_ = true;
}

void ShellyPro3EMEmu::note_power_queue_(bool queued) {
  power_queue_failed_ = !queued;
  if (queued) {
    last_power_queue_s_ = uptime_s();
    power_queued_ = true;
  }
}

void ShellyPro3EMEmu::publish_status_(const MeterSnapshot &meter) {
  if (!meter.ready(uptime_ms(), stale_after_ms_, pause_on_stale_))
    return;
  JsonDocument em;
  em_status_(em.to<JsonObject>(), meter);
  JsonDocument emdata;
  emdata_status_(emdata.to<JsonObject>(), meter);
  String payload;
  serializeJson(em, payload);
  const bool em_queued =
      broker_->publish(std::string(prefix_().c_str()) + "/status/em:0", payload.c_str(), payload.length(), 1, false);
  record_mqtt_(Route::EM, em_queued, payload.length(), nullptr, em.as<JsonObjectConst>());
  note_power_queue_(em_queued);
  payload.clear();
  serializeJson(emdata, payload);
  const bool emdata_queued =
      broker_->publish(std::string(prefix_().c_str()) + "/status/emdata:0", payload.c_str(), payload.length(), 1, false);
  record_mqtt_(Route::ENERGY, emdata_queued, payload.length(), nullptr, emdata.as<JsonObjectConst>());
  if (em_queued && emdata_queued) {
    status_publish_successes_++;
    last_status_publish_uptime_s_ = uptime_s();
  } else {
    status_publish_failures_++;
    ESP_LOGW(TAG, "Could not queue complete meter status to MQTT");
  }
}

void ShellyPro3EMEmu::publish_notification_(const char *component, const MeterSnapshot &meter) {
  if (!settings_.rpc_ntf || !meter.ready(uptime_ms(), stale_after_ms_, pause_on_stale_) || !clock_valid_.load())
    return;
  JsonDocument notification;
  notification["src"] = id_();
  notification["dst"] = prefix_() + "/events";
  notification["method"] = "NotifyStatus";
  JsonObject params = notification["params"].to<JsonObject>();
  params["ts"] = clock_->now().timestamp;
  JsonObject value = params[component].to<JsonObject>();
  if (strcmp(component, "em:0") == 0) {
    em_status_(value, meter);
    value.remove("user_calibrated_phase");
    value.remove("errors");
    for (const char phase : {'a', 'b', 'c'}) {
      const String key(phase);
      value.remove((key + "_errors").c_str());
      value.remove((key + "_flags").c_str());
    }
  } else {
    emdata_status_(value, meter);
  }
  value.remove("id");
  String payload;
  serializeJson(notification, payload);
  const bool queued = broker_->publish(std::string(prefix_().c_str()) + "/events/rpc", payload.c_str(), payload.length(), 1, false);
  const bool power = strcmp(component, "em:0") == 0;
  record_mqtt_(power ? Route::NOTIFY_EM : Route::NOTIFY_ENERGY, queued, payload.length(), "NotifyStatus", value);
  if (power)
    note_power_queue_(queued);
  if (queued)
    notification_publish_successes_++;
  else
    notification_publish_failures_++;
}

void ShellyPro3EMEmu::loop() {
  update_meter_();
  commit_config_();
  uint32_t reboot_after = reboot_after_.load();
  if (reboot_after != 0 && static_cast<int32_t>(millis() - reboot_after) >= 0 &&
      reboot_after_.compare_exchange_strong(reboot_after, 0))
    App.safe_reboot();
  if (initial_broker_apply_pending_ && wifi::global_wifi_component->is_connected()) {
    initial_broker_apply_pending_ = false;
    apply_broker_();
  }
  if (factory_reset_pending_.exchange(false)) {
    factory_reset_arm_deadline_ = 0;
    mqtt_apply_after_ = 0;
    factory_reset_();
  }
  uint32_t apply_after = mqtt_apply_after_.load();
  if (apply_after != 0 && static_cast<int32_t>(millis() - apply_after) >= 0 &&
      mqtt_apply_after_.compare_exchange_strong(apply_after, 0)) {
    mark_crash_stage("Mqtt.SetConfig", "apply");
    apply_broker_();
    mark_crash_stage("Mqtt.SetConfig", "applied");
  }
  update_pairing_();
  const bool connected = mqtt_apply_after_.load() == 0 && broker_->is_connected();
  mqtt_online_ = connected;
  if (connected && !was_connected_) {
    broker_connections_++;
    power_queued_ = false;
    power_queue_failed_ = false;
    publish_announce_(false);
    last_publish_ = 0;
    last_energy_notification_ = 0;
  }
  was_connected_ = connected;
  const uint32_t now = millis();
  if (last_clock_check_ == 0 || now - last_clock_check_ >= 1000) {
    const bool valid = clock_ != nullptr && clock_->now().is_valid();
    if (valid && !clock_valid_.load())
      last_publish_ = 0;
    clock_valid_ = valid;
    last_clock_check_ = now;
  }
  if (!connected || !meter_.ready(uptime_ms(), stale_after_ms_, pause_on_stale_)) {
    last_publish_ = 0;
    last_energy_notification_ = 0;
    return;
  }
  if (last_publish_ == 0 || now - last_publish_ >= publish_interval_ms_) {
    const auto meter = snapshot_();
    if (settings_.status_ntf)
      publish_status_(meter);
    if (settings_.rpc_ntf && clock_valid_.load()) {
      publish_notification_("em:0", meter);
      if (last_energy_notification_ == 0 || now - last_energy_notification_ >= 60000) {
        publish_notification_("emdata:0", meter);
        last_energy_notification_ = now;
      }
    }
    last_publish_ = now;
  }
}

}  // namespace esphome::shelly_pro_3em_emu
