"""ESPHome external component: a USB HID Power Device UPS on an ESP32-S3 USB host port.

The UPS's own HID report descriptor is parsed on the board, so values are read from
wherever that model puts them. Tested against an APC Smart-UPS C 1500 (SMC1500IC).
"""

import esphome.codegen as cg
from esphome.components import binary_sensor, sensor, text_sensor
from esphome.components.usb_host import register_usb_client, usb_device_schema
import esphome.config_validation as cv
from esphome.const import (
    CONF_UPDATE_INTERVAL,
    DEVICE_CLASS_BATTERY,
    DEVICE_CLASS_BATTERY_CHARGING,
    DEVICE_CLASS_CONNECTIVITY,
    DEVICE_CLASS_DURATION,
    DEVICE_CLASS_FREQUENCY,
    DEVICE_CLASS_POWER,
    DEVICE_CLASS_PROBLEM,
    DEVICE_CLASS_VOLTAGE,
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_MEASUREMENT,
    UNIT_HERTZ,
    UNIT_PERCENT,
    UNIT_SECOND,
    UNIT_VOLT,
)

CODEOWNERS = ["@kiwizznz"]
DEPENDENCIES = ["esp32"]
AUTO_LOAD = ["usb_host", "sensor", "binary_sensor", "text_sensor"]

hid_ups_ns = cg.esphome_ns.namespace("hid_ups")
HidUpsComponent = hid_ups_ns.class_("HidUpsComponent", cg.Component)
Metric = hid_ups_ns.enum("Metric", is_class=True)
Flag = hid_ups_ns.enum("Flag", is_class=True)

APC_VID = 0x051D
APC_SMART_UPS_PID = 0x0003

# key: (Metric enum member, schema)
SENSORS = {
    "battery_charge": (
        "BATTERY_CHARGE",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_PERCENT,
            accuracy_decimals=0,
            device_class=DEVICE_CLASS_BATTERY,
            state_class=STATE_CLASS_MEASUREMENT,
        ),
    ),
    "battery_runtime": (
        "BATTERY_RUNTIME",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_SECOND,
            accuracy_decimals=0,
            device_class=DEVICE_CLASS_DURATION,
            state_class=STATE_CLASS_MEASUREMENT,
            icon="mdi:timer-sand",
        ),
    ),
    "battery_voltage": (
        "BATTERY_VOLTAGE",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_VOLT,
            accuracy_decimals=2,
            device_class=DEVICE_CLASS_VOLTAGE,
            state_class=STATE_CLASS_MEASUREMENT,
        ),
    ),
    "battery_voltage_nominal": (
        "BATTERY_VOLTAGE_NOMINAL",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_VOLT,
            accuracy_decimals=1,
            device_class=DEVICE_CLASS_VOLTAGE,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
    ),
    "battery_charge_low": (
        "BATTERY_CHARGE_LOW",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_PERCENT,
            accuracy_decimals=0,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
            icon="mdi:battery-alert-variant-outline",
        ),
    ),
    "battery_charge_warning": (
        "BATTERY_CHARGE_WARNING",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_PERCENT,
            accuracy_decimals=0,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
            icon="mdi:battery-alert-variant-outline",
        ),
    ),
    "battery_runtime_low": (
        "BATTERY_RUNTIME_LOW",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_SECOND,
            accuracy_decimals=0,
            device_class=DEVICE_CLASS_DURATION,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
    ),
    "input_voltage": (
        "INPUT_VOLTAGE",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_VOLT,
            accuracy_decimals=1,
            device_class=DEVICE_CLASS_VOLTAGE,
            state_class=STATE_CLASS_MEASUREMENT,
        ),
    ),
    "input_frequency": (
        "INPUT_FREQUENCY",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_HERTZ,
            accuracy_decimals=1,
            device_class=DEVICE_CLASS_FREQUENCY,
            state_class=STATE_CLASS_MEASUREMENT,
        ),
    ),
    "output_voltage": (
        "OUTPUT_VOLTAGE",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_VOLT,
            accuracy_decimals=1,
            device_class=DEVICE_CLASS_VOLTAGE,
            state_class=STATE_CLASS_MEASUREMENT,
        ),
    ),
    "load": (
        "LOAD",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_PERCENT,
            accuracy_decimals=0,
            state_class=STATE_CLASS_MEASUREMENT,
            icon="mdi:gauge",
        ),
    ),
}

FLAGS = {
    "charging": (
        "CHARGING",
        binary_sensor.binary_sensor_schema(device_class=DEVICE_CLASS_BATTERY_CHARGING),
    ),
    "discharging": (
        "DISCHARGING",
        binary_sensor.binary_sensor_schema(icon="mdi:battery-arrow-down"),
    ),
    "low_battery": (
        "LOW_BATTERY",
        binary_sensor.binary_sensor_schema(device_class=DEVICE_CLASS_BATTERY),
    ),
    "replace_battery": (
        "REPLACE_BATTERY",
        binary_sensor.binary_sensor_schema(device_class=DEVICE_CLASS_PROBLEM),
    ),
    "overload": (
        "OVERLOAD",
        binary_sensor.binary_sensor_schema(device_class=DEVICE_CLASS_PROBLEM),
    ),
    "shutdown_imminent": (
        "SHUTDOWN_IMMINENT",
        binary_sensor.binary_sensor_schema(device_class=DEVICE_CLASS_PROBLEM),
    ),
}

CONF_ONLINE = "online"
CONF_CONNECTED = "connected"
TEXT_SENSORS = {
    "status": ("set_status_sensor", text_sensor.text_sensor_schema(icon="mdi:power-plug-battery")),
    "model": (
        "set_model_sensor",
        text_sensor.text_sensor_schema(entity_category=ENTITY_CATEGORY_DIAGNOSTIC, icon="mdi:information-outline"),
    ),
    "serial_number": (
        "set_serial_sensor",
        text_sensor.text_sensor_schema(entity_category=ENTITY_CATEGORY_DIAGNOSTIC, icon="mdi:barcode"),
    ),
    # UPS.PowerSummary.ManufactureDate, which NUT and apcupsd both read as the UPS's
    # manufacture date. The UPS sends no battery install or replacement date over USB.
    "manufacture_date": (
        "set_manufacture_date_sensor",
        text_sensor.text_sensor_schema(entity_category=ENTITY_CATEGORY_DIAGNOSTIC, icon="mdi:calendar"),
    ),
    "beeper": (
        "set_beeper_sensor",
        text_sensor.text_sensor_schema(entity_category=ENTITY_CATEGORY_DIAGNOSTIC, icon="mdi:volume-high"),
    ),
}

# Defaults match APC Smart-UPS (051D:0003). Set pid: 0 to accept any APC product ID.
CONFIG_SCHEMA = usb_device_schema(HidUpsComponent, vid=APC_VID, pid=APC_SMART_UPS_PID).extend(
    {
        cv.Optional(CONF_UPDATE_INTERVAL, default="30s"): cv.positive_time_period_milliseconds,
        # Hide charging-flag drops shorter than this (0s shows every one).
        cv.Optional("charging_off_delay", default="20s"): cv.positive_time_period_milliseconds,
        cv.Optional(CONF_ONLINE): binary_sensor.binary_sensor_schema(
            device_class=DEVICE_CLASS_POWER
        ),
        cv.Optional(CONF_CONNECTED): binary_sensor.binary_sensor_schema(
            device_class=DEVICE_CLASS_CONNECTIVITY,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
        **{cv.Optional(key): schema for key, (_, schema) in SENSORS.items()},
        **{cv.Optional(key): schema for key, (_, schema) in FLAGS.items()},
        **{cv.Optional(key): schema for key, (_, schema) in TEXT_SENSORS.items()},
    }
)


async def to_code(config):
    var = await register_usb_client(config)
    cg.add(var.set_update_interval(config[CONF_UPDATE_INTERVAL]))
    cg.add(var.set_charging_off_delay(config["charging_off_delay"]))

    for key, (member, _) in SENSORS.items():
        if conf := config.get(key):
            sens = await sensor.new_sensor(conf)
            cg.add(var.set_metric_sensor(getattr(Metric, member), sens))
    for key, (member, _) in FLAGS.items():
        if conf := config.get(key):
            bs = await binary_sensor.new_binary_sensor(conf)
            cg.add(var.set_flag_sensor(getattr(Flag, member), bs))
    if conf := config.get(CONF_ONLINE):
        bs = await binary_sensor.new_binary_sensor(conf)
        cg.add(var.set_online_sensor(bs))
    if conf := config.get(CONF_CONNECTED):
        bs = await binary_sensor.new_binary_sensor(conf)
        cg.add(var.set_connected_sensor(bs))
    for key, (setter, _) in TEXT_SENSORS.items():
        if conf := config.get(key):
            ts = await text_sensor.new_text_sensor(conf)
            cg.add(getattr(var, setter)(ts))
