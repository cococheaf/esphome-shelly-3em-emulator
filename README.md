# ESPHome Shelly Pro 3EM Emulator

An **ESP32-WROOM-32 DevKit** running ESPHome, using Home Assistant meter states as the source for a Shelly Pro 3EM Gen2-compatible RPC and MQTT interface. Designed for SunEnergyXT. This is not Shelly firmware, a physical meter, or a billing or safety device.

**[v1.2.1](https://github.com/cococheaf/esphome-shelly-3em-emulator/releases/tag/v1.2.1)** · [Installation und Updates auf Deutsch](FLASHEN.md) · [ESPHome configuration](shelly-pro-3em-esp32.yaml)

## Install or upgrade

1. Open the ESPHome Device Builder in Home Assistant. For a new node, use the example YAML and [secret names](secrets.yaml.example). For an existing node, back up your YAML and keep the node name, Wi-Fi, network settings, API encryption key, OTA settings and sensor mappings. Do not copy example credentials onto a running device.
2. The YAML references a tagged external component. Leave the tag fixed when updating ESPHome; change the reference explicitly to upgrade the emulator. No web server, Node.js or external assets are required on HA. For a fully local build, put the entire `components/shelly_pro_3em_emu` directory next to the YAML under `components/` and set `component_source: components`.
3. Validate, compile, then use USB for a new board or **Install → Wirelessly** for an existing ESPHome node. The same API and MQTT preference layout are used as in 1.1.0; a normal OTA update does not require pairing again. Do not erase flash or change the partition layout.
4. Open `http://<device-address>/`. Verify signs and units against the physical meter before using this for control.

The embedded page is compressed once at ESPHome code generation and sent from flash by the ESP32 on port 80. The browser renders the graphs and controls. The desktop, tablet and phone layouts include light and dark modes. Only the theme choice is kept in browser storage.

## Data path

HA pushes states through the [ESPHome native API](https://esphome.io/components/sensor/homeassistant/). The example maps SolarEdge meter values as follows:

| Value | Mapping |
| --- | --- |
| Signed total power | Already inverted HA total, positive import / negative export (W) |
| Phase power | A/B/C power, each multiplied by -1 for this meter |
| Voltage, current | A/B/C V and A |
| Power factor | A/B/C percentages divided by 100 |
| Frequency (optional) | One grid frequency in Hz for all phases. Omit the sensor and `frequency:` if unavailable. |
| Energy | HA cumulative kWh counters multiplied by 1000 for Shelly Wh |

Missing readings are JSON `null`, never zero. Phase current and apparent power are summed only when all required inputs are available. The HA total is authoritative. When the API subscription drops the emulator discards the old samples and waits for a new total. It does not maintain independent energy counters.

`stale_after` is the maximum time since the last HA power update (default 5 minutes, range 30 seconds to 60 minutes). A constant value need not generate another HA event. By default unchanged power shows a warning but continues to publish, as in 1.1.0. With `pause_on_stale: true`, old total power pauses periodic meter messages and suppresses active power in RPC status until a fresh total arrives. This cannot tell a downstream controller to discard its own cache.

## Web and diagnostics

| Path | Purpose |
| --- | --- |
| `/` | German dashboard, phase comparison, local diagnostics and device controls |
| `/emu/status` | Readiness, ages, connection state, clock, heap and queue counters |
| `/emu/history` | Signed power measured every 5 s; up to 30 minutes, with gaps for missing or stale power |
| `/emu/mqtt` | Ten most recent application-level MQTT messages or failed publication attempts, newest first |
| `/shelly`, `/rpc` | Device identity and Shelly-style RPC via HTTP or WebSocket |
| `/rpc/EM.GetStatus?id=0`, `/rpc/EMData.GetStatus?id=0` | [Instantaneous readings](https://shelly-api-docs.shelly.cloud/gen2/ComponentsAndServices/EM/) and counters |

**Diagnose → MQTT-Verkehr** shows received RPC and control messages, outgoing replies, announcements, status and notifications. Open a row to pause scrolling and inspect safe fields. **Fortsetzen** fetches the latest ten again. `~` replaces the device prefix and `<client>` replaces reply destinations. A field allowlist excludes credentials, raw RPC parameters and unrecognized payloads. This is not a packet capture: MQTT handshakes, keepalives, automatic birth/will and broker acknowledgements are not shown. TX means queued locally, not confirmed by SunEnergyXT.

Both histories are fixed-size RAM buffers. They survive browser refresh, not an ESP restart. The diagnostic report excludes identity, addresses and message bodies. The live status endpoint itself contains local network information; do not post its raw response publicly.

### Embed the page in local Home Assistant

By default the ESP32 sends `X-Frame-Options: SAMEORIGIN`. To allow one additional trusted origin, add this line **inside the existing** `shelly_pro_3em_emu:` block and update the device via ESPHome:

```yaml
  web_frame_origin: "http://homeassistant.local:8123"
```

Use the local Home Assistant address from your browser, including its port but no dashboard path. An IP address and a hostname are different origins. The [Webpage dashboard](https://www.home-assistant.io/dashboards/iframe/) still points to the **ESP32**. Only the HTML page switches to a `Content-Security-Policy: frame-ancestors` allowlist. The action key is still required. Remove the option and update again to restore the default.

This is for a trusted local HTTP network. HTTPS dashboards (including Home Assistant Cloud) cannot embed the ESP32's HTTP page. Do not expose the device to the internet.

## Pairing and MQTT

Use **Shelly Pairing starten** in HA or **Gerät** on the web page. Connect the phone to the temporary open `ShellyPro3EM-<MAC>` access point, then continue setup in SunEnergyXT. Keep the ESP32 on the target Wi-Fi. End pairing in HA or on the page after setup; otherwise the hotspot expires after ten minutes.

The [MQTT interface](https://shelly-api-docs.shelly.cloud/gen2/ComponentsAndServices/Mqtt/) supports RPC, `announce`, `status_update`, and QoS 1 `NotifyStatus` on `<prefix>/events/rpc`. When `rpc_ntf` is enabled it needs valid HA time. Power cadence is set by `meter_publish_interval` (1–60 s), not HA polling; energy notifications are scheduled every 60 s. Component status topics are independent and require `status_ntf` for periodic output. The example uses [`topic_prefix: null`](https://esphome.io/components/mqtt/) to keep automatic ESPHome entities and controls off the app broker. Explicit Shelly topics remain enabled.

- The web page requires the separate `emulator_action_key` for pairing, reboot and reset. It is not the OTA password or API encryption key. The key is cleared after submission. Reset additionally requires typing `RESET`, or pressing the HA reset button twice within ten seconds. Reset removes the broker settings and opens pairing. Reboot preserves settings.
- Configuration writes, Wi-Fi scanning and Shelly RPC reboot are allowed only over local HTTP/WS during active pairing, never through MQTT. The open pairing window is not authenticated. HTTP and broker traffic are unencrypted. Use only a trusted network; do not expose this service to the internet.
- Default logging is INFO. WARN or DEBUG trace RPC and redact string values and configuration inputs. Never publish personal YAML, logs, secrets or firmware. Shelly Cloud, calibration, billing data archives and some Shelly methods are not emulated.

## Development

ESPHome 2026.11.0 and 2026.12.2 were used for test builds. With private test secrets outside source control, override the component source to test the full example locally:

```sh
python -m unittest discover -s tests -p 'test_*.py'
esphome compile tests/compile.yaml
esphome -s component_source components compile shelly-pro-3em-esp32.yaml
c++ -std=c++17 -Icomponents/shelly_pro_3em_emu tests/component.test.cpp -o /tmp/emu-test
/tmp/emu-test
c++ -std=c++17 -Icomponents/shelly_pro_3em_emu -I/path/to/ArduinoJson/src tests/trace.test.cpp -o /tmp/trace-test
/tmp/trace-test
node tests/web-ui.test.cjs
node tests/preview.cjs /tmp/preview.html
```

The optional UI tests use Playwright with Chromium and WebKit. The standalone preview uses synthetic data and cannot send commands. Neither is needed to compile or update the ESP32. Never flash the compile fixture.
