# Zigbee Valve Regulator Coordinator (ESP32-C6 + Optional ESP32-C3 Web Companion)

This project implements a **Zigbee Gateway / Coordinator** centered around an **ESP32-C6** to automate the temperature scheduling of multiple **Zigbee TRVs** (Thermostatic Radiator Valves), such as the Sonoff TRVZB.

## Operating Modes

You can deploy the project in three firmware variants (the first two are the ESP32-C6 modes selected via `menuconfig`; all three can be flashed from the [Web Flasher](#web-flasher--serial-log-monitor)):

| Firmware | Hardware | How it works |
|----------|----------|--------------|
| **ESP32-C6 — Standalone** *(default)* | **1× ESP32-C6** | Connects to Wi-Fi at boot to sync time via SNTP and download `config.json` from a URL (e.g. **Forgejo** or **GitHub**), then shuts down Wi-Fi so the 2.4 GHz radio is dedicated to Zigbee. Wi-Fi + URL are stored in NVS. |
| **ESP32-C6 — Companion (UART)** | **ESP32-C6** (+ ESP32-C3) | Zigbee only (zero Wi-Fi/radio sharing). Time and `config.json` are pushed by the ESP32-C3 over a 3-wire UART link; schedules keep running autonomously on the C6 (NVS fallback). **No Wi-Fi/URL configuration needed.** |
| **ESP32-C3 — Web Companion** | **ESP32-C3** (+ ESP32-C6 Companion) | Stays on Wi-Fi serving an always-on **Web UI & REST API**. Wi-Fi credentials and device name are stored in NVS (no URL needed). |

## Key Features

- **Automated Scheduling**: Supports multiple daily time slots per valve (`start` inclusive, `end` exclusive, including overnight slots). Outside active slots, valves fall back to `temp_low`. In Standalone mode, fetches `config.json` over Wi-Fi from **Forgejo** (local/self-hosted) or **GitHub** (see [Configuration URL](#configuration-url)).
- **Dedicated Zigbee Radio**: Never time-shares Wi-Fi and Zigbee on the ESP32-C6 — either Wi-Fi shuts down after boot (Standalone) or runs on a separate ESP32-C3 (Companion).
- **Room Temperature Monitoring**: Periodically reads and receives ZCL Thermostat `local_temperature` (`0x0201 / 0x0000`) from connected TRVs.
- **Manual Control**: The physical **BOOT button** on the ESP32-C6 toggles all valves between HIGH and LOW. In Companion mode, you can also override all valves or individual valves (`Auto` / `High` / `Low` / custom °C) from the browser.
- **Auto-Pairing & Identification**: Matches joining Zigbee devices by their **64-bit IEEE address**. In Companion mode, unknown joining valves appear directly in the Web UI for one-click onboarding.
- **Self-Healing**: Periodically re-sends the current setpoint to every valve; in Standalone mode restarts to retry when config or time could not be obtained at boot.

## Hardware Required

- **ESP32-C6** Development Board.
- *(Optional, for Web Companion mode)* **ESP32-C3** Development Board + 3 jumper wires (`TX`, `RX`, `GND`).
- A status **LED** (default GPIO15 on C6, configurable via `menuconfig`) — optional, used for visual feedback.
- One or more **Zigbee TRVs**. Tested with the **Sonoff TRVZB**. Other valves work only if they expose the standard ZCL Thermostat cluster (`0x0201`) on endpoint 1; Tuya-based valves (including many Moes models) use a proprietary cluster and are **not** supported.
- Wi-Fi environment (WPA/WPA2) with internet access for SNTP (and remote JSON fetching in Standalone mode).

## Development Environment Setup

This project requires the Espressif IoT Development Framework [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c6/get-started/index.html), **v5.3 or a later 5.x release** (CI builds with `release-v5.3`). Follow the official installation steps.

> **ESP-IDF 6 is not supported yet**: it requires esp-zigbee-lib 2.x, which replaces the `esp_zb_*` API used here with a new `ezb_*` API (and changes the Zigbee storage partition), so it needs a port of the Zigbee layer.

The Zigbee libraries (`esp-zboss-lib`, `esp-zigbee-lib` 1.6.x) are downloaded automatically by the IDF Component Manager on the first build.

Typical setup on Ubuntu/Debian (see the official guide for other systems):

```bash
sudo apt install git wget flex bison gperf python3 python3-pip python3-venv cmake ninja-build ccache libffi-dev libssl-dev dfu-util libusb-1.0-0
cd <path-to>/esp-idf
git submodule update --init --recursive
./install.sh esp32c6,esp32c3   # omit esp32c3 if using Standalone mode only
. ./export.sh                  # required in every new shell
```

### Troubleshooting

| Symptom | Cause / fix |
|---------|-------------|
| `"cmake" must be available on the PATH` | Install the system prerequisites above (`cmake`, `ninja-build`, ...). |
| `xtensa-esp32-elf-gcc ... not found` | The target is still `esp32`: a previous `idf.py set-target esp32c6` failed (e.g. because of the missing `cmake`). Run `idf.py fullclean && idf.py set-target esp32c6`. |
| `git submodule update --init --recursive` suggested by CMake, or `ESP-IDF vX-dirty` | ESP-IDF submodules are out of sync: run that command inside the `esp-idf` directory. |
| `JSON download failed` with an `esp-tls` / certificate error | The server certificate is not signed by a public CA (or the clock is not synchronized). See the *HTTPS note*. |

---

## Mode 1: Standalone ESP32-C6 (Default)

### Secrets & Runtime Configuration

You can configure `WIFI_SSID`, `WIFI_PASS`, `BASE_URL`, and `DEVICE_NAME` in two ways (**NVS takes precedence** over `secrets.h`):

1. **At runtime via NVS (recommended for pre-built CI/Release binaries)**: Open the [Web Flasher](docs/), select **ESP32-C6 — Standalone** and use the **Configure** tab to write settings directly to flash (`0x9000`) over USB, or send `CFG SET ssid=...` / `pass=...` / `url=...` / `name=...` + `CFG REBOOT` over the primary serial console.
2. **At compile time**: Copy `main/secrets.example` to `main/secrets.h` (git-ignored) and fill in:

| Define        | Description                                                              |
|---------------|--------------------------------------------------------------------------|
| `WIFI_SSID`   | Wi-Fi network name.                                                      |
| `WIFI_PASS`   | Wi-Fi password.                                                          |
| `BASE_URL`    | Base URL of the repository hosting `config.json`, without trailing `/`.  |
| `DEVICE_NAME` | Name of this coordinator, used as the log tag on the serial monitor.     |

### Configuration URL

In Standalone mode, the firmware downloads the configuration from:

```
<BASE_URL>/raw/branch/main/config.json
```

This is the **Forgejo** raw-file layout (self-hosted, so everything stays in-house/local), e.g. `http://forgejo.local:3000/user/heating-config` or `https://forgejo.example.com/user/heating-config`. For **GitHub** or other hosts, adjust the URL suffix in `main/ha_valve_regulator.c` accordingly.

> **HTTPS note**: HTTPS URLs are verified against the ESP-IDF default CA certificate bundle (`esp_crt_bundle_attach`, e.g. Let's Encrypt / public CAs), after SNTP sets the system clock. Self-signed certificates or custom private CAs are not trusted without embedding their root CA; use plain HTTP on a trusted local network in that case.

### Build and Flash (Standalone)

1. Set the target to ESP32-C6:
   ```bash
   idf.py set-target esp32c6
   ```
2. Build and flash the firmware:
   ```bash
   idf.py build flash monitor
   ```

---

## Mode 2: Dual-Chip Web Companion (ESP32-C6 + ESP32-C3)

In Companion mode, the ESP32-C3 runs an always-on Wi-Fi web server (storing `config.json` in its own NVS flash — no Forgejo/GitHub or external server needed) and communicates with the ESP32-C6 over a line-delimited JSON (NDJSON) UART1 link.

### 1. Wiring

Connect 3 wires between the two boards (defaults avoid strapping, USB, and UART0 console pins on both chips; all pins are configurable via `menuconfig`):

| ESP32-C6 (Coordinator) | ESP32-C3 (Web Companion) | Notes |
|------------------------|--------------------------|-------|
| **GPIO6** (UART1 TX)   | **GPIO5** (UART1 RX)     | 3.3 V logic |
| **GPIO7** (UART1 RX)   | **GPIO4** (UART1 TX)     | 3.3 V logic |
| **GND**                | **GND**                  | Common ground |

> **Hardware tips**:
> - Keep the two PCB antennas a few centimeters apart rather than stacked directly on top of each other.
> - Pin the Zigbee channel away from your home Wi-Fi channel (e.g. Zigbee channel 25, enabled in `sdkconfig.defaults.companion`).
> - If powering both boards from one supply, use at least a 5 V 1 A adapter to handle Wi-Fi TX peaks cleanly.

### 2. Flash the ESP32-C6 (Companion Mode)

No `main/secrets.h` is needed on the C6 in Companion mode. Enable `Companion (UART bridge to ESP32-C3)` in `idf.py menuconfig` under *Valve Regulator Configuration → Coordinator control mode*, or build with the provided defaults overlay:

```bash
idf.py -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.companion" set-target esp32c6
idf.py build flash monitor
```

### 3. Flash the ESP32-C3 (`companion_c3/`)

Wi-Fi credentials and the device name are read at runtime from NVS (namespace `app_cfg`), falling back to `companion_c3/main/secrets.h` (placeholders such as `YOUR_WIFI_SSID` are ignored). Pick one:

- **Pre-built binary (recommended)**: flash **ESP32-C3 — Web Companion** from the [Web Flasher](#web-flasher--serial-log-monitor), then use its *Configure* tab (Wi-Fi + device name) or the serial console `CFG SET ssid=...` / `pass=...` / `name=...` + `CFG REBOOT` (also `CFG GET`, `CFG CLEAR`). Without Wi-Fi configured the C3 logs a warning and does not start the Web UI.
- **Compile-time**: copy `companion_c3/main/secrets.example` to `companion_c3/main/secrets.h` and fill in `WIFI_SSID` and `WIFI_PASS`, then:
   ```bash
   cd companion_c3
   idf.py set-target esp32c3
   idf.py build flash monitor
   ```

Check the serial monitor for the printed IP address (`Web UI: http://<ip>/`) and open it in your browser.

> **Note**: the NVS image written by the Web Flasher replaces the whole NVS partition, including the schedule saved by the C3 Web UI (re-save it from the browser). The `CFG` serial console reads the primary console (UART0 by default); on boards that only expose the native USB port, enable `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG` in `menuconfig`.

### Web UI & REST API

The embedded single-page Web UI (no Node.js/npm required to build) provides:
- **Live Valve Dashboard**: connection status, short address, measured room temperature (`local_temperature`), active target, and manual override badges.
- **Schedule & Valve Editor**: add/edit/remove valves, temperatures, and up to 8 time slots per valve, persisted in C3 NVS and synced to C6 (plus an advanced raw `config.json` editor).
- **One-Click Pairing**: open/close Zigbee pairing (`permit_join`) and onboard newly discovered unknown valves directly from the browser.
- **Manual Overrides**: force `HIGH`, `LOW`, `Auto`, or a custom temperature globally or per valve.

REST endpoints exposed by the ESP32-C3:
- `GET /` — Embedded Web UI
- `GET /api/status` — Combined C3 telemetry (IP, RSSI, NTP time, C6 link status) and C6 Zigbee status
- `GET /api/config` / `PUT /api/config` — Read or validate/save/sync `config.json`
- `POST /api/permit_join` — `{"seconds": 60}` (`0` to close)
- `POST /api/override` — `{"ieee": "all" | "<16hex>", "mode": "auto" | "high" | "low" | "temp", "temp": 2150}` (`"temp"` required only when `"mode": "temp"`)
- `POST /api/sync` — Trigger an immediate time + config + status sync to the C6

---

## JSON Configuration Format

Both Standalone and Companion modes share the exact same `config.json` schema:

```json
{
  "devices": [
    {
      "name": "Living Room",
      "ieee": "00124b002a123456",
      "enabled": true,
      "config": {
        "temp_high": 2100,
        "temp_low": 1700,
        "schedule": [
          { "start": "07:00", "end": "09:00" },
          { "start": "18:00", "end": "22:00" }
        ]
      }
    }
  ]
}
```

| Field         | Description                                                                                                  |
|---------------|--------------------------------------------------------------------------------------------------------------|
| `name`        | Display name, max 31 characters (longer names are truncated).                                                |
| `ieee`        | 64-bit IEEE address as 16 hex digits (`0x` prefix and `:` separators allowed). Use `"-1"` if not known yet: unknown joining valves are printed on the serial monitor (and shown in the C3 Web UI). |
| `enabled`     | `true` to control the valve. **Defaults to `false`** if omitted.                                             |
| `temp_high`   | Temperature inside the slots, in 1/100 °C (e.g. `2100` = 21.00 °C). Default `2100`.                          |
| `temp_low`    | Temperature outside the slots, in 1/100 °C. Default `1600`.                                                  |
| `schedule`    | List of `"HH:MM"` slots; `start` is inclusive, `end` exclusive. A slot may cross midnight (e.g. `23:00`–`06:00`). The same schedule applies every day. |

Limits and validation:
- Max **8 devices** and **8 slots per device**; extra entries are ignored.
- Max file size **4 KB**; a larger file is rejected.
- Temperatures outside **500–3500** (5–35 °C) are rejected and the default is kept.
- Slots with an invalid time are skipped; unknown fields are ignored.

## Web Flasher & Serial Log Monitor

The [`docs/`](docs/) directory contains a static browser utility (Chrome, Edge, or Opera over HTTPS or `http://localhost`) powered by **ESP Web Tools**, **esptool-js**, and the **Web Serial API**. In the *Install* tab pick the firmware first:

| Selection | Chip | *Configure* tab (NVS `app_cfg` at `0x9000`) |
|-----------|------|---------------------------------------------|
| **ESP32-C6 — Standalone** | `ESP32-C6` | Wi-Fi SSID/password, `BASE_URL`, device name |
| **ESP32-C6 — Companion (UART)** | `ESP32-C6` | Nothing to configure (Zigbee only) |
| **ESP32-C3 — Web Companion** | `ESP32-C3` | Wi-Fi SSID/password, device name (no URL) |

- **Flash the hosted CI/Release build**: [`.github/workflows/pages.yml`](.github/workflows/pages.yml) builds and merges all three firmware images and deploys `docs/` + manifests (`manifest.json`, `manifest-c6-companion.json`, `manifest-c3-companion.json`) + the downloadable `.bin` files + `versions.json` (the version list, including mirrored GitHub Releases) to GitHub Pages on pushes to `master`/`develop`, version tags and releases (enable *Settings → Pages → Source: GitHub Actions* in your repository). Older releases that only contain the ESP32-C6 Standalone binary remain selectable for that firmware.
- **Configure runtime settings (NVS)**: Write the settings directly to the NVS partition (`0x9000`) via USB flash (without touching `zb_storage` Zigbee pairings; the page also checks that the connected chip matches the selected firmware) or over the serial console (`CFG SET` / `CFG GET` / `CFG REBOOT`).
- **Flash a local build**: Select your application binary (`build/ha_valve_regulator.bin` or `companion_c3/build/valve_companion_c3.bin` at offset `0x10000`), a merged binary (`0x0`), or the 3-part ESP-IDF build (`bootloader.bin`, `partition-table.bin`, application `.bin`).
- **Live Serial Logs**: Connect over USB (`115200` baud), reset the board from the browser, filter by log level (`E`/`W`/`I`/`D`) or text, copy/download `.log` files, and copy newly discovered Zigbee TRV `ieee` addresses with one click.

To run the web page locally:
```bash
python3 -m http.server -d docs 8080
```
Then open `http://localhost:8080`.

## Development

- **Repository layout**:
  - `main/` — ESP32-C6 Zigbee coordinator firmware (Standalone + Companion UART bridge).
  - `components/valve_common/` — Shared pure-C99 config parser (`config_parser.c`), NDJSON UART protocol (`uart_proto.c`), and `jsmn.h`.
  - `companion_c3/` — Standalone ESP-IDF project for the optional ESP32-C3 Wi-Fi/Web companion.
  - `docs/` — Web Flasher (GitHub Pages) for the three firmware variants.
  - `.github/scripts/` — Shared build/merge (`build_target.sh`) and manifest/Pages/release assembly (`fw_assets.py`) used by the workflows.
  - `test/host/` — Off-target host unit tests for `config_parser` and `uart_proto`.

- **Tunable settings**: exposed via `idf.py menuconfig` under *Valve Regulator Configuration* (defined in `main/Kconfig.projbuild`) and *Valve Companion (ESP32-C3) Configuration* (defined in `companion_c3/main/Kconfig.projbuild`). Key C6 options:

  | Option                            | Default                        | Description                                                  |
  |-----------------------------------|--------------------------------|--------------------------------------------------------------|
  | `VALVE_CONTROL_MODE`              | `VALVE_MODE_STANDALONE`        | Standalone (Wi-Fi at boot) or Companion (UART to ESP32-C3).  |
  | `VALVE_LED_GPIO`                  | 15                             | Status LED pin.                                              |
  | `VALVE_BUTTON_GPIO`               | 9                              | Manual override (BOOT) button pin.                           |
  | `VALVE_ZB_ENDPOINT`               | 1                              | Coordinator endpoint.                                        |
  | `VALVE_ZB_MAX_CHILDREN`           | 10                             | Max joined devices.                                          |
  | `VALVE_ZB_SCAN_ALL_CHANNELS`      | y                              | Scan all channels at network formation (else fixed channel). |
  | `VALVE_ZB_PRIMARY_CHANNEL`        | 13                             | Fixed channel, when scanning is disabled.                    |
  | `VALVE_PERMIT_JOIN_SECONDS`       | 30                             | Pairing window after each boot.                              |
  | `VALVE_RESYNC_MINUTES`            | 30                             | Periodic re-send of the current target (0 = off).            |
  | `VALVE_DEGRADED_RESTART_MINUTES`  | 30                             | Standalone only: restart delay after failed config/SNTP boot.|
  | `VALVE_NTP_SERVER`                | `pool.ntp.org`                 | Standalone only: SNTP server.                                |
  | `VALVE_TIMEZONE`                  | `CET-1CEST,M3.5.0,M10.5.0/3`   | POSIX timezone string.                                       |
  | `VALVE_UART_PORT / TX_GPIO / RX_GPIO / BAUD`| `1 / 6 / 7 / 115200` | Companion only: UART link settings to ESP32-C3.              |

- **Host unit tests**: The portable parsing/scheduling logic (`components/valve_common/config_parser.c`) and UART protocol (`components/valve_common/uart_proto.c`) are unit-tested off-target — no ESP-IDF required:
  ```bash
  cmake -S test/host -B build_host
  cmake --build build_host
  ctest --test-dir build_host --output-on-failure
  ```
- **Formatting**: Code style is enforced with `clang-format` 15 (config in `.clang-format`; the vendored `components/valve_common/include/jsmn.h` is excluded). Check with:
  ```bash
  find main components/valve_common companion_c3/main \( -name '*.c' -o -name '*.h' \) ! -name 'jsmn.h' -exec clang-format --dry-run --Werror {} +
  ```
- **CI & Releases**:
  - `.github/workflows/ci.yml` runs all three firmware builds (`esp32c6` standalone — uploading `firmware-esp32c6`, `esp32c6` companion, and `esp32c3` web companion), host unit tests, and `clang-format` on every push and pull request.
  - `.github/workflows/release.yml` builds all three firmware images (via `.github/scripts/build_target.sh`) and attaches them to GitHub Releases whenever a `v*` tag or release is published: the historical `ha_valve_regulator-esp32c6-merged.bin` (+ `ha_valve_regulator.bin`, `bootloader.bin`, `partition-table.bin`, `manifest.json`) are unchanged, and `ha_valve_regulator-esp32c6-companion-merged.bin` / `ha_valve_regulator-esp32c3-web-companion-merged.bin` (+ their parts and `manifest-c6-companion.json` / `manifest-c3-companion.json`) are added, plus `SHA256SUMS.txt`.
  - `.github/workflows/pages.yml` builds the same three targets and deploys the Web Flasher with the latest firmware and mirrored releases to GitHub Pages (`.github/scripts/fw_assets.py` generates the manifests and `versions.json`).

## Initialization Sequence

### Standalone Mode (ESP32-C6)
1. **NVS Init**: Prepares internal storage and loads runtime settings.
2. **Wi-Fi Connect**: Connects to the configured SSID (waits up to 20 s).
3. **SNTP Sync**: Synchronizes the internal clock with network time (waits up to 30 s) so TLS certificate validation has a valid date.
4. **HTTP(S) Download**: Fetches the TRV configuration JSON.
5. **Wi-Fi Shutdown**: De-initializes Wi-Fi components to dedicate the 2.4 GHz radio to Zigbee.
6. **Zigbee Start**: Initializes the Zigbee Coordinator (forming a new network on first boot) and opens the network for pairing.

If the SNTP sync or the download fails, the coordinator still starts, but the schedule stays suspended until a restart (see *Re-sync & recovery* below).

### Companion Mode (ESP32-C6 + ESP32-C3)
1. **ESP32-C6**: Initializes NVS, loads the last saved fallback `config.json` (if any), starts UART1 (`uart_bridge`), and launches the Zigbee Coordinator without ever starting Wi-Fi.
2. **ESP32-C3**: Initializes NVS, loads the master `config.json`, starts UART1 (`c6_link`), connects to Wi-Fi, syncs SNTP, starts the HTTP server, and pushes time + `config.json` to the C6 whenever either board boots or time/config changes.

## Usage

- **Pairing**: Put your TRV into pairing mode within the pairing window (or click **Pair (60s)** in the C3 Web UI). Once it joins the network, the ESP32-C6 matches its IEEE address against the JSON config and immediately applies the current target temperature. Unknown valves are logged on the serial monitor and surfaced in the Web UI.
- **Monitoring**: View live status via the Web UI (Companion mode) or serial monitor (`Ctrl+]` to exit; a status summary including measured room temperatures is printed every 5 minutes).
- **Manual Override**: Press the **BOOT button** on the C6 to force all valves HIGH/LOW, or use the Web UI controls for global or per-valve overrides. Scheduled automation resumes at the next time slot transition (or when clicking **Auto**).
- **Re-sync & recovery**: The current target is re-sent to every connected valve at startup and every 30 minutes (`VALVE_RESYNC_MINUTES`), and room temperature is polled every 5 minutes. In Standalone mode, if config download or SNTP fails at boot, the schedule stays suspended (valves are left untouched) and the board restarts after 30 minutes (`VALVE_DEGRADED_RESTART_MINUTES`) to retry.
- **LED feedback (ESP32-C6)**:
  - N blinks after config load: N devices loaded from JSON/NVS.
  - 1 long blink (1 s): time synchronized (Standalone mode).
  - N blinks at Zigbee start: N previously paired devices restored.
  - Fast double blink: a joining valve matched the config.

## License

This project is licensed under the **MIT License** - see the [LICENSE](LICENSE) file for details.

### Third-Party Components
This project uses the following third-party components:
- **[jsmn](components/valve_common/include/jsmn.h)**: Minimal JSON tokenizer (MIT License).
- **[switch_driver](main/switch_driver.c)**: Button driver from the Espressif Zigbee examples (Espressif license, see file header; note its restrictions on binary redistribution).
- **espressif__esp-zboss-lib**: Zigbee stack (Custom DSR/Espressif License).
- **espressif__esp-zigbee-lib**: ESP-Zigbee SDK (Apache License 2.0).
