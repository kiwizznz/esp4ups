# esp4ups: put a USB-only APC UPS on your network with an ESP32-S3

Many APC UPSs can only be monitored over USB. To see one in Home Assistant you normally need a Raspberry Pi or a PC next to it running NUT or apcupsd. This project replaces that computer with a small ESP32-S3 dev board. The board reads the UPS over USB and shows up in Home Assistant's **ESPHome** integration, with the battery level, runtime, on-battery status and more.

APC's SmartConnect models are a common case. Their green SmartConnect Ethernet port only reports to APC's cloud service, not to anything on your local network.

![OpenSCAD render of the board in its 3D-printed case](case/renders/assembly.png)

## Tested with

| UPS | USB ID | UPS firmware | Result |
|---|---|---|---|
| APC Smart-UPS C 1500 with SmartConnect (SMC1500IC) | `051D:0003` | 02.0 (ID 1061) and 06.0 (ID 1028) | Every value listed below reads correctly |

Tested with ESPHome 2026.12.1. The config needs ESPHome 2026.11 or newer.

Other UPSs that use the standard USB HID Power Device protocol should work, because the board reads each UPS's own description of its data instead of assuming a layout. That includes other APC Smart-UPS and Back-UPS models, and possibly other brands. They're untested, so please open an issue with what you find. For a Back-UPS, set `pid: 0x0002`. For another brand, set `vid` and `pid` (see [Settings](#settings)).

## What you get in Home Assistant

| Entity | Notes |
|---|---|
| **Status** | NUT-style words: `OL` (on mains), `OB` (on battery), `CHRG`, `DISCHRG`, `LB` (low battery), `RB` (replace battery), `OVER` (overload). `Disconnected` or `No data` when the UPS isn't talking. |
| **On mains power**, **Charging**, **Discharging** | On/off |
| **Low battery**, **Replace battery**, **Overload**, **Shutdown imminent** | Problem flags, set by the UPS |
| **Battery charge** | % |
| **Battery runtime** | Seconds left at the current load. Home Assistant can show it in minutes: change the entity's display unit. |
| **Battery voltage**, **Battery nominal voltage** | V |
| **Low battery charge level**, **Low battery runtime level** | The UPS's own thresholds for its low-battery warning |
| **Model**, **Serial number**, **Manufacture date**, **Beeper** | Read from the UPS |
| **Battery installed** | A date you set. The UPS doesn't report when its battery was replaced, so set this after a battery swap. Until then it's the UPS's manufacture date. The board stores it. |
| **Battery age** | Years since *Battery installed*. APC batteries typically last 3 to 5 years. |
| **UPS connected**, **Wi-Fi signal**, **Uptime**, **IP address**, **Restart** | The board itself |

**How often.** The SMC1500IC sends its status every 6 seconds, and the board passes each change on as soon as it arrives. Battery charge, runtime and the other values are read every 30 seconds.

**Not available on the SMC1500IC:** load, watts, and input and output voltage. This model doesn't include them in its standard USB data. If your UPS does, add `input_voltage`, `output_voltage` and `load` (see [Settings](#settings)).

The board only reads from the UPS. It can't shut the UPS down, run a self-test or change its settings.

## Hardware, for each UPS

- **An ESP32-S3 dev board with two USB-C ports**, such as the common "ESP32-S3-DevKitC-1 N16R8" boards (16 MB flash, 8 MB PSRAM), about US$10 to 15. The one tested is labelled **YN038-V1.1**.
  - Why this board: the ESP32-S3 has its own USB port that can act as a USB *host*, which is what talking to a UPS needs. The second USB-C port goes through a USB-serial chip, so the board can be powered and send logs while its own USB port belongs to the UPS. A plain ESP32 has no USB host and won't work.
  - Other ESP32-S3 boards should work if their native USB port is on a connector. See [Settings](#settings) for boards with different flash or PSRAM.
- **5 V on the UPS port.** The board has to supply 5 V to the UPS on its native USB port. These boards have two solder pads on the underside, labelled `USB-OTG` (sometimes `IN-OUT`), that connect it. The YN038-V1.1 ships with them already bridged with solder. If yours aren't, bridge them with a blob of solder. Without this the UPS never shows as connected.
- **A USB-C to USB-B cable** (a "printer cable") from the board's native USB port to the UPS's USB port.
- **A 5 V USB charger plugged into one of the UPS's battery-backed outlets**, powering the board through its USB-serial port. If the charger isn't on the UPS, the board goes offline exactly when the power fails.
- Optionally, the [3D-printed case](#3d-printed-case).

**Which port is which.** One USB-C port goes through the USB-serial chip, usually labelled `COM` or `UART`: it powers the board, and it's the one to use for the first flash and for logs. The other is the ESP32-S3's own USB, usually labelled `USB` or `OTG`: it goes to the UPS. On the YN038-V1.1, looking down at the side with the metal Wi-Fi module and the USB ports pointing away from you, the power port is on the left and the UPS port is on the right. The case marks the power port with a dot and the UPS port with a ring.

```
UPS battery outlet ── 5 V charger ──▶ board's COM/UART port
board's USB/OTG port ── USB-C to USB-B cable ──▶ UPS's USB port
```

Only one device can use a UPS's USB port, so unplug any Pi, NAS or PC that's connected to it now.

## Setup

### Option 1: ESPHome Builder (the Home Assistant add-on)

You don't need to download this repo.

1. In ESPHome Builder, open **Secrets** (top right) and add the secrets that [`secrets.yaml.example`](secrets.yaml.example) lists. You may already have `wifi_ssid` and `wifi_password`. Add:
   - `fallback_ap_password`: the password for the hotspot the board starts if it can't join your Wi-Fi.
   - An API encryption key for each UPS, for example `ups_office_api_key`. A key is 32 random bytes in base64. The [ESPHome API docs](https://esphome.io/components/api/) show a freshly generated one, or run `python3 -c 'import os,base64;print(base64.b64encode(os.urandom(32)).decode())'`.
2. Click **New device**, give it a name, pick **ESP32-S3**, and skip the install. Click **Edit** on the new device and replace everything with the contents of [`ups-example.yaml`](ups-example.yaml). Change `device_name`, `friendly_name` and the name of the `api_key` secret to suit.
3. Connect the board's **COM/UART** port to your computer. Click **Install**, then **Plug into this computer**. That needs Chrome or Edge, and Home Assistant open over HTTPS. If you don't have that, choose **Manual download** and flash the file with [ESPHome Web](https://web.esphome.io/). The first build downloads the ESP-IDF toolchain, so it takes a while. Later updates go over Wi-Fi with **Install → Wirelessly**.

### Option 2: the command line

```bash
git clone https://github.com/kiwizznz/esp4ups.git
cd esp4ups
python3 -m venv .venv
.venv/bin/pip install esphome
cp secrets.yaml.example secrets.yaml      # then fill it in (see step 1 above)
.venv/bin/esphome run ups-office.yaml     # with the board's COM/UART port plugged in
```

`ups-office.yaml` and `ups-garage.yaml` are two example devices that build from your clone, so you can change the component's code. Copy one for each UPS you have. After the first flash, update over Wi-Fi with `.venv/bin/esphome run ups-office.yaml --device ups-office.local`, and watch logs with `.venv/bin/esphome logs ups-office.yaml`.

### Add it to Home Assistant

Plug the board into the UPS (see [Hardware](#hardware-for-each-ups)). Home Assistant discovers it: go to **Settings → Devices & services**, click **Add** on the new device, and paste its API key. If you had the UPS in Home Assistant another way, such as apcupsd or NUT, remove that integration.

## Settings

Change settings by adding them to your device's own file, next to the `substitutions`. They're merged with `ups-common.yaml`, and yours win. For example:

```yaml
hid_ups:
  charging_off_delay: 0s
  input_voltage:
    name: "Input voltage"
```

| `hid_ups` option | Default | |
|---|---|---|
| `vid`, `pid` | `0x051D`, `0x0003` | USB vendor and product ID to look for. APC Back-UPS use `pid: 0x0002`. `pid: 0` accepts any product from that vendor. |
| `update_interval` | `30s` | How often to read battery charge, runtime and the other values. Status changes go out when the UPS reports them, whatever this is set to. |
| `charging_off_delay` | `20s` | See [Reliability](#reliability). `0s` shows every change. |
| `input_voltage`, `input_frequency`, `output_voltage`, `load` | off | Extra sensors, for UPSs that report them. Give each a `name`. |

For a board with different memory, override `esp32: flash_size:` (for example `8MB`) and `psram: mode:` (`quad` for boards with 2 MB of PSRAM). For a board with no PSRAM, add `psram: !remove`.

## Reliability

- **If the UPS stops answering.** Some APC firmware occasionally stops responding over USB until it's re-plugged ([report](https://github.com/maverick1982/esp32-nut/issues/138)). If the board hears nothing for 2 minutes, *Status* changes to `No data` and *UPS connected* turns off, so you can alert on that instead of trusting stale readings. After 10 minutes of silence the board restarts itself to reconnect. A restart doesn't cut the 5 V to the UPS's USB port, so if the UPS itself is stuck, unplug its USB cable for a few seconds.
- **Charging blips.** While topping up a full battery, the SMC1500IC turns its charging flag off for a single 6-second report about once a minute, in bursts. To keep Home Assistant's history and logbook clean, *Charging* (and `CHRG` in *Status*) only shows as off once the flag has stayed off for `charging_off_delay`. Power events are never delayed, and on battery, charging shows as off at once.
- **Restarts and updates.** After a restart or firmware update the board reconnects to the UPS by itself.

## 3D-printed case

[`case/`](case/) has an OpenSCAD model and ready-to-print STLs for the YN038-V1.1. The board's header pins press into slots in the tray, and ribs under the snap-on lid clamp the board down. One opening takes both USB-C plugs, marked with a dot for power and a ring for the UPS. Screw ears let you mount it behind the UPS. Everything prints without supports. [`case/README.md`](case/README.md) covers printing, fit and adapting it to another board.

## How it works

`components/hid_ups` is an ESPHome external component built on ESPHome's `usb_host`.

1. When the UPS is plugged in, the board reads its HID report descriptor (the UPS's own description of the data it sends, and where) and parses it ([`hid_parser.cpp`](components/hid_ups/hid_parser.cpp)). Each value is then read from wherever this model puts it. That's why it works where the community `ups_hid` components, which assume Back-UPS report numbers, misread the SMC1500IC.
2. [`ups_decoder.cpp`](components/hid_ups/ups_decoder.cpp) maps HID usage paths, such as `UPS.PowerSummary.RemainingCapacity`, to values. It uses the same mapping as the APC driver in NUT's `usbhid-ups`.
3. Status flags arrive on the UPS's interrupt endpoint (every 6 seconds on the SMC1500IC) and changes are published straight away. Everything else is read with GET_REPORT every `update_interval`.

The board logs which reports the UPS sends by itself, how often, and when each status change arrived. That helps when trying a new model:

```
[D][hid_ups]: Interrupt reports since last summary: 07:5 0C:5 0D:5 12:5 13:5
[I][hid_ups]: Status changed: interrupt report 07, 6008 ms after the previous one
```

## Tests

The parser and decoder have desktop tests against the SMC1500IC's real report descriptor and reports captured from a live unit. They need a C++20 compiler:

```bash
tests/run_tests.sh
```

[`tests/dump_descriptor.cpp`](tests/dump_descriptor.cpp) prints every field in a descriptor, which helps when looking at a new UPS model.

## Troubleshooting

| Problem | Check |
|---|---|
| *UPS connected* stays off | The cable is in the board's native USB/OTG port, not the COM/UART port. The `USB-OTG` pads are bridged (see [Hardware](#hardware-for-each-ups)). Nothing else is plugged into the UPS's USB port. |
| The board goes offline when the power fails | Its charger isn't on one of the UPS's battery-backed outlets. |
| *Status* says `No data` | The UPS stopped answering. The board restarts itself after 10 minutes. If that doesn't fix it, unplug the UPS's USB cable for a few seconds. |
| A value looks wrong on another UPS model | Open an issue with the board's log from when the UPS connects (`esphome logs`), and the *Model* it shows. |
| Can't find the board after flashing | If it can't join Wi-Fi it starts a hotspot named `<device_name> Hotspot`, using `fallback_ap_password`. Join it to enter your Wi-Fi details. |

## Alternatives and credits

- [NUT](https://networkupstools.org/) and [apcupsd](http://www.apcupsd.org/) are the usual way to monitor a USB UPS from a computer. The value mapping here follows NUT's APC HID driver.
- [esp32-nut](https://github.com/maverick1982/esp32-nut) runs a full NUT server on an ESP32-S3. Use it if you want a NUT server instead of native ESPHome entities. Its issue reports documented the APC firmware quirk handled above.

## License

[MIT](LICENSE)
