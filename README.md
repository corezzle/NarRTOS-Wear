# NarRTOS Wear

**English** | [Türkçe](README.tr.md)

> 📖 **Before you start:** installation, build, flashing, architecture, app development and troubleshooting are covered
> step by step in the **[NarRTOS Wear Wiki](https://www.corezzle.com/document-content/narrtos-wear-6)**.
> If you are using the project for the first time, follow it from there; this README is only a short summary.
> The documentation is in Turkish, with English pages under `docs/panel-content/en/`.

> ⚠️ **Engineering samples.** The hardware described here is at engineering-sample stage. Series
> production will use a new hardware revision; pin assignments and power settings may change.

**Open-source embedded operating system for the ESP32-S3.** A complete runtime for smart devices with a
touch screen (wearables, monitoring devices, control panels), built on the FreeRTOS kernel with the
LVGL 9 graphics library.

Sister project: [NarRTOS Drive](https://github.com/corezzle/NarRTOS-Drive) (vehicle tracking device without a screen).

## Where to buy · Website

Boards and kits for NarRTOS are available at the **[Corezzle Shop](https://shop.corezzle.com)**.
For more about Corezzle and our products, visit **[corezzle.com](https://www.corezzle.com/en)**.

## What it offers

| | |
|---|---|
| **Dual-core task architecture** | UI drawing and sensor/service work run on separate cores |
| **Modular app framework** | Apps register through a lifecycle interface (launcher, watch face, settings, alarm, gallery, step counter, weather, notifications, store) |
| **Event-based communication** | Lightweight publish/subscribe bus; services never call each other directly |
| **Ready-made services** | Power (AXP2101), time (RTC+NTP), Wi-Fi, BLE (ANCS notification mirroring), audio, IMU (ICM-42670 APEX), OTA, telemetry |
| **Over-the-air updates** | OTA with A/B partitions; manifest-based version management |
| **Telemetry + positioning** | Wi-Fi based location without GPS; reports to a server over MQTT |
| **Command interface** | The same text commands over USB serial or BLE (`help`) |

## Supported boards

| PlatformIO environment | Hardware |
|---|---|
| `nar_esp32s3_saat` | NAR-ESP32S3R16: ESP32-S3R16V, 32 MB flash, 2.06" AMOLED 410×502 (CO5300), touch, AXP2101 PMIC |

From v0.3.0 on, only this board is supported. The last release for the older test boards (2.06" AMOLED
development board, 1.8" AMOLED, 1.28" round LCD) is **v0.2.0**.

The pin map and power settings of this board are in [Hardware](#hardware) below and in
`src/core/os_config.h` (`pin.md` describes the earlier development board); porting to a new board is described in
`docs/panel-content/en/06-hardware-and-board-variants.md`.

## Hardware

### Power (PMIC)

The board uses an **X-Powers AXP2101** power management chip on I2C (address `0x34`, SDA GPIO15,
SCL GPIO14). Engineering samples carry the linear-charger version of the chip (Chip ID `0x47`): its LDO
outputs start switched off and its registers lose their values when power is removed, so the firmware
writes the settings it needs on every boot.

| Output | Feeds | Set by this firmware |
|---|---|---|
| DCDC1 | VCC3V3: ESP32-S3, flash and PSRAM | 3.3 V (always on) |
| ALDO1 | A3V3: touch controller, RTC and the I2C pull-up resistors | 3.3 V |
| ALDO2 | Brought out to a board pin (display power on the watch) | 3.3 V, switched on by the display driver |
| ALDO3 | Vibration motor | 3.0 V |
| ALDO4 | Motion sensor I/O supply (VDDIO) | 3.3 V, switched on before ALDO1 |
| DCDC2, DCDC3, DCDC4, BLDO1, BLDO2, DLDO1, DLDO2 | Not connected | — |
| DCDC5 | Not used: its output is tied to the VSYS node, keep it off | — |

Other settings written at boot (`src/drivers/power/axp2101_driver.cpp`):

- Charge current: 0.3 C of the battery capacity (`BATT_CAPACITY_MAH` in `src/core/os_config.h`).
- USB input current limit 1500 mA, minimum USB input voltage 4.36 V.
- Battery fuel gauge and the battery, USB, system voltage and chip temperature measurements are on.
  The TS input is set so it does not block charging.
- The PMIC's own long-press power-off (REG `0x22` bit 1) is turned off. On engineering samples the
  power-key line can stay low, and the PMIC would otherwise cut the power 6 seconds after start-up.
- If the PMIC does not answer at boot (unpowered chips can pull the I2C lines down), `src/hal/i2c_bus.cpp`
  switches the LDOs on with a one-off bit-banged write and then starts the normal I2C driver.
- The PMIC's PWROK output drives the ESP32-S3 reset line (CHIP_PU). The PMIC interrupt line is not
  connected; the firmware polls the chip.
- The TS pin has a 10 kΩ thermistor.

### Pin map

ESP32-S3 GPIO numbers as used by the `nar_esp32s3_saat` build (source: `src/core/os_config.h` and the drivers).

| GPIO | Connected to |
|---|---|
| 0 | Top button (BOOT), active low |
| 1 / 2 / 3 | microSD CMD / CLK / D0 (SDMMC, 1-bit) |
| 4 / 5 / 6 / 7 | Display QSPI D0 / D1 / D2 / D3 (CO5300) |
| 8 | Display reset |
| 9 | Touch reset |
| 10 | Side button, active low |
| 11 | Display QSPI clock |
| 12 | Display chip select |
| 13 | Display tearing-effect (TE) output |
| 14 / 15 | I2C SCL / SDA, 400 kHz, shared bus (see the address list below) |
| 16 | I2S MCLK (audio) |
| 17 | microSD DAT3, held high in 1-bit mode |
| 18 | Vibration motor (through a transistor) |
| 19 / 20 | USB D− / D+ (USB Serial/JTAG: console and flashing) |
| 21 | Motion sensor INT1 (can wake the chip from deep sleep) |
| 38 | Touch interrupt |
| 39 | RTC interrupt (not used yet) |
| 40 | I2S data out to the ES8311 speaker codec |
| 41 | I2S bit clock |
| 42 | I2S data in from the ES7210 microphone ADC |
| 43 / 44 | UART0 TX / RX, connected to the on-board cellular modem (nRF9151) |
| 45 | I2S word select |
| 46 | Speaker amplifier enable (NS4150B) |
| 47 | Cellular modem power switch (high = modem powered) |
| 48 | Cellular modem enable |
| 33–37 | Used by the octal PSRAM; not available |

I2C devices on GPIO14/15:

| Address | Device |
|---|---|
| `0x15` | CST820 touch controller |
| `0x18` | ES8311 speaker codec (`0x19` on some samples) |
| `0x34` | AXP2101 PMIC |
| `0x40` | ES7210 microphone ADC |
| `0x51` | PCF85063 real-time clock |
| `0x68` | ICM-42670-P motion sensor |

## Quick start

With PlatformIO installed and the board connected over USB:

```bash
git clone https://github.com/corezzle/NarRTOS-Wear.git
cd NarRTOS-Wear
pio run -e nar_esp32s3_saat -t upload
pio device monitor
```

If this is your first setup, see `docs/panel-content/en/03-getting-started.md` (step by step, from installing
Python, PlatformIO and VS Code to the first boot). To flash from the browser without installing anything,
see `docs/web-install/`.

OTA and telemetry need a server address. `OTA_BACKEND_HOST` in `platformio.ini` holds an example local
address; change it for your own server, or set it permanently on the device with the
`set backend http://<ip>:3001` command.

## Documentation

The wiki's source files are in the repository:

- `docs/panel-content/`: full documentation set (TR), `docs/panel-content/en/` (EN)
- `docs/wiki/`: the same content in wiki form; `docs/wiki-html/`: single-file HTML version
- `docs/video/`: sources of the introduction and tutorial videos
- `pin.md`, `esp32s3_power_map.md`: hardware reference for the earlier development board

Main topics: architecture, kernel and services, app development, user interface, command interface,
telemetry and positioning, OTA, server setup, troubleshooting.

## Directory layout

```
src/core/       app manager, event bus, OS tick, configuration and pin maps
src/services/   power, time, Wi-Fi, BLE, OTA, telemetry, sensors, audio, commands, CAN, ...
src/drivers/    display, touch, PMIC, IMU, RTC, audio codec, CAN (TWAI)
src/apps/       built-in apps
src/assets/     fonts, icons, logos
tools/          serial/BLE helpers, measurement and test scripts
scripts/        release packager (release.py), helper scripts
docs/           documentation
```

## Release packaging

`scripts/release.py` produces, for each environment, the OTA image, a single-file full flash image and the
browser flashing manifests; with `--upload` it sends them to the OTA server (requires the
`OTA_ADMIN_TOKEN` environment variable).

## Third-party components

- [ESP-IDF](https://github.com/espressif/esp-idf) (Apache-2.0)
- [LVGL 9](https://github.com/lvgl/lvgl) (MIT)
- Nunito and Rubik fonts (SIL Open Font License)
- The initialization sequences in the display drivers are taken from the panel manufacturers' reference examples.

## License

Apache License 2.0. See the `LICENSE` and `NOTICE` files for details.
When you use, modify or distribute the code, keeping the copyright line and the license text is enough.

---

Corezzle Electronics
