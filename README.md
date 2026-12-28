# NarRTOS Wear

**English** | [Türkçe](README.tr.md)

> 📖 **Before you start:** installation, build, flashing, architecture, app development and troubleshooting are covered
> step by step in the **[NarRTOS Wear Wiki](https://www.corezzle.com/document-content/narrtos-wear-6)**.
> If you are using the project for the first time, follow it from there; this README is only a short summary.
> The documentation is in Turkish, with English pages under `docs/panel-content/en/`.

**Open-source embedded operating system for the ESP32-S3.** A complete runtime for smart devices with a
touch screen (wearables, monitoring devices, control panels), built on the FreeRTOS kernel with the
LVGL 9 graphics library.

Sister project: [NarRTOS Drive](https://github.com/corezzle/NarRTOS-Drive) (vehicle tracking device without a screen).

## Where to buy

Boards and kits for NarRTOS are available at the **[Corezzle Shop](https://shop.corezzle.com)**.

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

Pin maps are in `src/core/os_config.h` and `pin.md`; porting to a new board is described in
`docs/panel-content/en/06-hardware-and-board-variants.md`.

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
- `pin.md`, `esp32s3_power_map.md`: hardware reference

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
