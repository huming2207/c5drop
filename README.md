# c5drop

Experimental Apple AirDrop receiver for **ESP32-C5** (`ESP32-C5-WROOM-N16R8`, 16 MB Flash / 8 MB Quad PSRAM) built with stock **ESP-IDF v6.1** and C++23.

Allows an unmodified stock iPhone or Mac (AirDrop set to **Everyone** / **Everyone for 10 Minutes**) to AirDrop files directly to the ESP32-C5 over 5 GHz AWDL, stream-extract them into PSRAM, and pull them to a host computer over USB Serial/JTAG.

## Hardware & Notes

- **Target:** `esp32c5` (`ESP32-C5-WROOM-N16R8` — 16 MB QIO Flash, 8 MB Quad PSRAM @ 80 MHz)
- **Framework:** Stock ESP-IDF v6.1 (no PlatformIO)
- **Why USB Serial/JTAG instead of USB MSC?** The ESP32-C5 has a fixed-function USB Serial/JTAG controller (hardwired CDC-ACM + JTAG) and no USB-OTG peripheral (`SOC_USB_OTG_SUPPORTED` is false), so it cannot enumerate as a native USB Mass Storage Class device. Files cached in PSRAM are pulled over the built-in USB CDC-ACM port with `tools/c5drop_pull.py`.

## How It Works

```text
Stock iPhone / Mac
  │  1. BLE Apple Continuity AirDrop wake beacon (0x004C, type 0x05)
  │  2. 5 GHz AWDL L2 (ch 149 / 44) Action PSF/MIF + Data frames -> custom esp_netif (awdl0, IPv6 fe80::)
  │  3. IPv6 mDNS (_airdrop._tcp.local, ff02::fb:5353, port 8770, flags=1019)
  │  4. TLS 1.2 HTTPS on [::]:8770 (/Discover, /Ask, /Upload with chunked transfer + Expect: 100-continue)
  │  5. Streaming Apple DVZip (zlib + 0x80000000 raw blocks) / gzip / raw POSIX cpio extractor
  ▼
PSRAM File Store (up to 32 files, 6 MB budget, CRC32 verified)
  │
  ▼  USB Serial/JTAG CDC-ACM (framed Base64 CLI)
Mac / Host (`tools/c5drop_pull.py`)
```

## Project Layout

- `main/main.cpp` — Startup and subsystem wiring
- `main/airdrop/ble_beacon.*` — NimBLE Apple Continuity AirDrop discovery beacon
- `main/airdrop/awdl_link.*` — 5 GHz raw 802.11 AWDL Action/Data framing, social channel scan (`149`, `44`), peer clock/election sync, and custom LwIP IPv6 `esp_netif`
- `main/airdrop/mdns_airdrop.*` — Lightweight IPv6 mDNS responder for `_airdrop._tcp.local`
- `main/airdrop/airdrop_server.*` — `esp-tls` HTTPS server on `[::]:8770` handling `/Discover`, `/Ask`, and `/Upload`
- `main/airdrop/bplist.*` — Zero-STL binary plist (`bplist00`) builder/scanner
- `main/airdrop/cpio_gzip.*` — Streaming Apple DVZip (`application/x-dvzip`), gzip (via ESP32-C5 ROM `miniz`), and POSIX `odc`/`newc` cpio extractor
- `main/storage/psram_store.*` — Fixed-slot PSRAM cache with CRC32 integrity
- `main/comm/serial_bridge.*` — USB Serial/JTAG CLI (`ls`, `get <idx>`, `rm <idx>`, `clear`, `info`, `help`)
- `tools/c5drop_pull.py` — Host script to list, pull, and verify files from PSRAM

## Build & Flash

Make sure ESP-IDF v6.1 is exported in your shell:

```bash
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

## Receiving & Pulling Files

1. Power/boot the ESP32-C5 and wait for `c5drop ready` in the monitor.
2. On an iPhone or Mac, open AirDrop (enable **Everyone** / **Everyone for 10 Minutes**) and send a file (up to ~6 MB) to **ESP32-C5**.
3. Wait for the transfer to finish (**Sent** on iOS / `CPIO TRAILER!!!` + `Cached [0] ...` in the monitor).
4. Exit `idf.py monitor` (`Ctrl-]`) and pull the files to your Mac:

```bash
# List cached files
python3 tools/c5drop_pull.py ls

# Pull all files into ./received (verifies size and CRC32)
mkdir -p received
python3 tools/c5drop_pull.py pull-all -o ./received

# Clear PSRAM cache
python3 tools/c5drop_pull.py clear
```

*(Pass `-p /dev/cu.usbmodemXXXX` if multiple USB serial devices are connected. Requires `pyserial`, or run with your ESP-IDF Python environment.)*

## Limitations & Disclaimer

- **Experimental prototype:** Implements the unauthenticated "Everyone" AirDrop flow only; "Contacts Only" Apple ID verification is not implemented.
- **Volatile storage:** Files are held in PSRAM (6 MB budget) and are cleared on reboot.
- **Region/channel:** Configured for country code `CN` scanning 5 GHz social channels `149` and `44`. Adjust in `main/airdrop/awdl_link.cpp` if your region uses different regulatory settings.
- **Not affiliated with Apple Inc.** Intended for personal experimentation and learning only.
