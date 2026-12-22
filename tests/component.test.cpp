#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

#include "control.h"
#include "meter.h"
#include "mqtt_trace.h"

using namespace esphome::shelly_pro_3em_emu;

static void meter_test() {
  MeterSnapshot meter;
  assert(!meter.ready(100, 30'000, false));
  meter.set_connected(true);
  assert(!meter.ready(101, 30'000, false));
  assert(std::isnan(meter.current_sum()) && std::isnan(meter.apparent_sum()));
  meter.power = {0, 0};
  assert(meter.ready(0, 30'000, true));
  assert(meter.ready(30'000, 30'000, true));
  assert(!meter.ready(30'001, 30'000, true));
  assert(meter.ready(30'001, 30'000, false));
  meter.power = {-300, UINT32_MAX - 1000};
  assert(meter.power.age_ms(uint64_t{UINT32_MAX} + 500) == 1500);
  assert(meter.power.age_ms(1) == 0);
  assert(meter.power.outdated(uint64_t{UINT32_MAX} * 2, 30'000));
  for (auto &phase : meter.phases)
    phase.current = {2.0f, 50};
  assert(meter.current_sum() == 6);
  assert(std::isnan(meter.apparent_sum()));
  for (auto &phase : meter.phases)
    phase.voltage = {230.0f, 51};
  assert(meter.apparent_sum() == 1380);
  meter.phases[1].current = {NAN, 55};
  assert(std::isnan(meter.current_sum()) && std::isnan(meter.apparent_sum()));
  meter.frequency = {49.97f, 101};
  meter.import_energy = {345678.0f, 105};
  meter.set_connected(false);
  meter.set_connected(true);
  assert(!meter.ready(50, 30'000, false));
  assert(!meter.frequency.valid() && !meter.import_energy.valid() && !meter.phases[0].current.valid());
  meter.power = {INFINITY, 51};
  assert(!meter.ready(51, 30'000, false));
  meter.power = {74, 52};
  assert(meter.ready(52, 30'000, true));
}

static void history_test() {
  PowerHistory history;
  static_assert(sizeof(history) < 1600);
  assert(history.size() == 0 && history.due(0));
  history.record(0, -315.7f);
  history.record(4, 10);
  assert(history.size() == 1 && history.at(0) == -316 && !history.due(4));
  history.record(15, 0);
  assert(history.size() == 4 && history.at(1) == PowerHistory::GAP);
  assert(history.at(2) == PowerHistory::GAP && history.at(3) == 0);
  history.record(20, NAN);
  assert(history.at(4) == PowerHistory::GAP);
  for (int i = 5; i <= 2000; i++)
    history.record(5 * i, i);
  assert(history.size() == 361 && history.end_s() == 10000);
  for (size_t i = 0; i < history.size(); i++)
    assert(history.at(i) == 1640 + static_cast<int>(i));
  history.record(24 * 3600, 20);
  assert(history.at(359) == PowerHistory::GAP && history.at(360) == 20);
  history.record(24 * 3600 + 5, std::numeric_limits<float>::max());
  assert(history.at(360) == PowerHistory::GAP);
}

static void trace_test() {
  MqttTrace log;
  static_assert(sizeof(log) < 2048);
  assert(log.size() == 0);
  for (int n = 0; n < 101; ++n) {
    TraceMessage msg;
    msg.route = n % 2 == 0 ? Route::NOTIFY_EM : Route::RPC;
    msg.values[0] = -n;
    log.append(msg);
  }
  assert(log.size() == 10);
  for (uint32_t i = 0; i < log.size(); ++i) {
    const auto &m = log.newest(i);
    assert(m.seq == 101 - i && m.values[0] == -100.0f + i);
    assert(m.incoming() == (i % 2 != 0));
    assert(std::string(m.topic()) == (m.incoming() ? "~/rpc" : "~/events/rpc"));
  }
  for (auto key : METER_FIELDS)
    for (auto forbidden : {"pass", "secret", "token", "client", "user", "ssid", "server", "key", "prefix"})
      assert(strstr(key, forbidden) == nullptr);
}

static void pairing_test() {
  for (const auto *name : {"WiFi.Scan", "Wifi.Scan", "Mqtt.SetConfig", "MQTT.SetConfig", "Wifi.SetConfig",
                           "WiFi.SetConfig", "Shelly.Reboot"}) {
    assert(!rpc_allowed(name, true, false));
    assert(!rpc_allowed(name, false, false));
    assert(!rpc_allowed(name, false, true));
    assert(rpc_allowed(name, true, true));
  }
  assert(rpc_allowed("EM.GetStatus", false, false));
  assert(rpc_allowed("Shelly.GetStatus", true, false));
  PairingWindow window;
  assert(window.remaining(0) == 0);
  const uint32_t start = UINT32_MAX - 1000;
  window.start(start);
  assert(window.remaining(start) == PairingWindow::DURATION_MS);
  assert(window.remaining(start + 3000) == PairingWindow::DURATION_MS - 3000);
  window.close_soon(start + 4000);
  window.close_soon(start + 5000);
  assert(window.remaining(start + 5999) == 1);
  assert(window.remaining(start + 6000) == 0);
  window.start(10000);
  assert(window.remaining(610000) == 0);
  window.start(610001);
  window.stop();
  assert(window.remaining(610002) == 0);
}

int main() {
  meter_test();
  history_test();
  trace_test();
  pairing_test();
  printf("Meter, history (%zu B), MQTT trace (%zu B) and pairing: OK\n", sizeof(PowerHistory), sizeof(MqttTrace));
}
