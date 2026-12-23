import gzip
from pathlib import Path
from urllib.parse import urlsplit

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import mqtt, sensor, time
from esphome.components.esp32 import include_builtin_idf_component
from esphome.const import CONF_ID

AUTO_LOAD = ["json"]
DEPENDENCIES = ["api", "mqtt", "wifi", "esp32"]

CONF_MQTT_ID = "mqtt_id"
CONF_TOTAL_POWER = "total_power"
CONF_IMPORT_ENERGY = "import_energy"
CONF_EXPORT_ENERGY = "export_energy"
CONF_PHASES = "phases"
CONF_VOLTAGE = "voltage"
CONF_CURRENT = "current"
CONF_POWER = "power"
CONF_POWER_FACTOR = "power_factor"
CONF_PHASE_IMPORT_ENERGY = "import_energy"
CONF_PHASE_EXPORT_ENERGY = "export_energy"
CONF_PUBLISH_INTERVAL = "publish_interval"
CONF_TIME_ID = "time_id"
CONF_ACTION_KEY = "action_key"
CONF_STALE_AFTER = "stale_after"
CONF_FREQUENCY = "frequency"
CONF_PAUSE_ON_STALE = "pause_on_stale"
CONF_WEB_FRAME_ORIGIN = "web_frame_origin"

emu_ns = cg.esphome_ns.namespace("shelly_pro_3em_emu")
ShellyPro3EMEmu = emu_ns.class_("ShellyPro3EMEmu", cg.Component)


def validate_web_frame_origin(value):
    """Accept one HTTP origin, never an arbitrary CSP source list."""
    value = cv.string_strict(value)
    try:
        parsed = urlsplit(value)
        host, port = parsed.hostname, parsed.port
    except ValueError as err:
        raise cv.Invalid("Invalid Home Assistant origin") from err
    if not host or not host.isascii() or len(host) > 253:
        raise cv.Invalid("Expected a hostname or IPv4 address")
    if host.split(".")[-1].isdigit():
        cv.ipv4address(host)
    else:
        for label in host.split("."):
            cv.hostname(label)
            if label.startswith("-") or label.endswith("-"):
                raise cv.Invalid("Invalid hostname label")
    # Reconstruct the origin to exclude credentials, paths, wildcards and
    # whitespace (including control characters stripped by urlsplit).
    origin = f"http://{host}"
    if port is not None:
        origin += f":{cv.port(port)}"
    if value.lower() not in (origin, origin + "/"):
        raise cv.Invalid("Use http://host[:port] without a path or credentials")
    return origin


PHASE_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_VOLTAGE): cv.use_id(sensor.Sensor),
        cv.Required(CONF_CURRENT): cv.use_id(sensor.Sensor),
        cv.Required(CONF_POWER): cv.use_id(sensor.Sensor),
        cv.Required(CONF_POWER_FACTOR): cv.use_id(sensor.Sensor),
        cv.Required(CONF_PHASE_IMPORT_ENERGY): cv.use_id(sensor.Sensor),
        cv.Required(CONF_PHASE_EXPORT_ENERGY): cv.use_id(sensor.Sensor),
    }
)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(ShellyPro3EMEmu),
        cv.GenerateID(CONF_MQTT_ID): cv.use_id(mqtt.MQTTClientComponent),
        cv.Required(CONF_TOTAL_POWER): cv.use_id(sensor.Sensor),
        cv.Optional(CONF_FREQUENCY): cv.use_id(sensor.Sensor),
        cv.Optional(CONF_PAUSE_ON_STALE, default=False): cv.boolean,
        cv.Optional(CONF_WEB_FRAME_ORIGIN): validate_web_frame_origin,
        cv.Required(CONF_IMPORT_ENERGY): cv.use_id(sensor.Sensor),
        cv.Required(CONF_EXPORT_ENERGY): cv.use_id(sensor.Sensor),
        cv.Required(CONF_TIME_ID): cv.use_id(time.RealTimeClock),
        cv.Required(CONF_ACTION_KEY): cv.sensitive(
            cv.All(cv.string_strict, cv.Length(min=20, max=96))
        ),
        cv.Required(CONF_PHASES): cv.All(cv.ensure_list(PHASE_SCHEMA), cv.Length(min=3, max=3)),
        cv.Optional(CONF_PUBLISH_INTERVAL, default="1s"): cv.All(
            cv.positive_time_period_milliseconds,
            cv.Range(min=cv.TimePeriod(seconds=1), max=cv.TimePeriod(seconds=60)),
        ),
        cv.Optional(CONF_STALE_AFTER, default="5min"): cv.All(
            cv.positive_time_period_milliseconds,
            cv.Range(min=cv.TimePeriod(seconds=30), max=cv.TimePeriod(minutes=60)),
        ),
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    include_builtin_idf_component("esp_http_server")
    broker = await cg.get_variable(config[CONF_MQTT_ID])
    var = cg.new_Pvariable(config[CONF_ID], broker)
    await cg.register_component(var, config)
    # Serve immutable gzip bytes from flash. The ESP32 never compresses or expands the page.
    page = gzip.compress(Path(__file__).with_name("web_ui.html").read_bytes(), mtime=0)
    asset = cg.shared_progmem_array("shelly_emu_html_gz", cg.uint8, list(page))
    cg.add(var.set_web_ui(asset, len(page)))
    if CONF_WEB_FRAME_ORIGIN in config:
        policy = "frame-ancestors 'self' " + config[CONF_WEB_FRAME_ORIGIN]
        cg.add(var.set_frame_policy(policy))
    cg.add(var.set_total_power(await cg.get_variable(config[CONF_TOTAL_POWER])))
    if CONF_FREQUENCY in config:
        cg.add(var.set_frequency(await cg.get_variable(config[CONF_FREQUENCY])))
    cg.add(var.set_pause_on_stale(config[CONF_PAUSE_ON_STALE]))
    cg.add(var.set_import_energy(await cg.get_variable(config[CONF_IMPORT_ENERGY])))
    cg.add(var.set_export_energy(await cg.get_variable(config[CONF_EXPORT_ENERGY])))
    cg.add(var.set_publish_interval(config[CONF_PUBLISH_INTERVAL].total_milliseconds))
    cg.add(var.set_stale_after(config[CONF_STALE_AFTER].total_milliseconds))
    cg.add(var.set_action_key(config[CONF_ACTION_KEY]))
    cg.add(var.set_clock(await cg.get_variable(config[CONF_TIME_ID])))
    for index, phase in enumerate(config[CONF_PHASES]):
        for key, method in (
            (CONF_VOLTAGE, "set_voltage"),
            (CONF_CURRENT, "set_current"),
            (CONF_POWER, "set_power"),
            (CONF_POWER_FACTOR, "set_power_factor"),
            (CONF_PHASE_IMPORT_ENERGY, "set_phase_import_energy"),
            (CONF_PHASE_EXPORT_ENERGY, "set_phase_export_energy"),
        ):
            cg.add(getattr(var, method)(index, await cg.get_variable(phase[key])))
