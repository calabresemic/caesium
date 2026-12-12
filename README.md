# Caesium — GPS-Disciplined NTP Time Server

> **Disclaimer:** This is a hobby/learning project. It works well enough for home lab use, but has not been rigorously validated for production or safety-critical timekeeping. There may be bugs.

Homebrew Stratum-1 NTP server using an ESP32-PoE-ISO and a SparkFun MAX-M10S (u-blox M10) GNSS module.

I built this because I got bored and wanted to try to build an accurate NTP server for using on my local network. There are probably some valid use cases for this such as machines needing higher accurate time than can be provided over the network. I didn't really have a good use case other than that it seemed cool to build a stratum 1 time server.

## Features

- Stratum-1 NTP server using GPS PPS for microsecond-accurate timekeeping
- lwIP raw UDP API for low-jitter NTP response (no socket/task overhead)
- Push/callback GPS architecture: PPS ISR captures the second boundary, UBX-NAV-PVT callback identifies which second
- Crystal drift compensation: measures PPS-to-PPS intervals and corrects sub-second interpolation
- Leap second forwarding: polls UBX-NAV-TIMELS hourly and sets NTP LI bits per RFC 5905
- Staleness detection: stops serving GPS time if no PPS+PVT sync for 5 seconds
- Internet NTP fallback: when GPS is unavailable, serves time from upstream NTP servers as a secondary (stratum = upstream + 1), and runs without a GPS module attached at all
- Ethernet connectivity with mDNS (`caesium.local`)

## Hardware

### Bill of Materials

| Part | Notes |
|------|-------|
| [Olimex ESP32-PoE-ISO](https://www.olimex.com/Products/IoT/ESP32/ESP32-POE-ISO/open-source-hardware) | ESP32 with hardware Ethernet (LAN8720 PHY). May work on other ESP32 boards but wired Ethernet is important for low-jitter NTP. |
| [SparkFun MAX-M10S GNSS Breakout](https://www.sparkfun.com/products/18037) | u-blox M10 receiver with PPS output (GPS-18037). The firmware is written for the M10: its 9600 baud default and its configuration keys. |
| [GPS Antenna (SMA)](https://www.adafruit.com/product/960) | Any active or passive GPS antenna with SMA connector. |
| Steel plate / ground plane | Improves GPS antenna reception. A metal shelf or mounting plate works. |

### Wiring

| GPS Breakout | ESP32-PoE-ISO | Notes |
|--------------|---------------|-------|
| 3V3 | 3V3 | Power |
| GND | GND | Ground |
| PPS | GPIO 16 | 1Hz pulse, rising edge = top of second |
| TX | GPIO 36 | GPS transmits → ESP32 receives (UART1 RX) |
| RX | GPIO 4 | ESP32 transmits → GPS receives (UART1 TX) |

## Building

Requires [PlatformIO](https://platformio.org/) 🇺🇦 - I use the VSCode plugin which sets everything up, but if you have it installed you can build with:

```bash
pio run
```

## Internet NTP fallback

Source priority is **GPS → internet NTP → unsynchronized**. A small SNTP client runs in its own task on core 0 (away from the GPS UART loop on core 1) and polls upstream servers every 1024 s while GPS is healthy, to stay warm, and every 64 s while it is serving. While on the fallback, Caesium answers as an honest secondary server: stratum = upstream + 1, refid = upstream IPv4, and the upstream root delay/dispersion plus its own path, so clients that also see a real stratum 1 prefer it. Samples older than 1 hour are not served.

The client checks replies the way RFC 5905 asks: random origin nonce, kiss-o'-death codes (stops asking that server), unsynchronized upstreams, timing loops (an upstream whose refid is our own IP), and delay spikes.

If no GPS module answers at boot, Caesium serves internet time and looks for the module every 30 s, so it can be wired in later without reflashing.

Settings live in [`src/config.h`](src/config.h): the server list (put your router first if it runs NTP; avoid leap-smearing servers like time.google.com), poll intervals and maximum sample age. Set `FALLBACK_NTP_ENABLED 0` for the original GPS-only behaviour.

## Settings page

Browse to `http://<board IP>/` (the address is printed on the USB serial log at boot). On first visit you set an admin password; after that, sign in as `admin`. The page shows live status and lets you change:

- **Network:** hostname, DHCP or static IP (address, mask, gateway, DNS)
- **GPS:** on/off. Off means the UART is never probed and only internet time is served
- **Internet NTP fallback:** on/off, up to 4 upstream servers, poll intervals, maximum sample age
- **MQTT:** broker, port, username/password, base topic, Home Assistant discovery and its prefix
- **Admin password**

Saving validates everything, stores it in flash (NVS) and reboots. Values in `src/config.h` are the defaults used until you save, and after a factory reset. The MQTT password is never sent back to the browser.

The web server and MQTT client run as low-priority tasks on core 0, so they can't delay the GPS loop (core 1) or NTP replies (lwIP's tcpip_thread). Basic auth isn't encrypted: keep the page on a management VLAN. mDNS has been removed; use the IP address.

**NTP clients:** the page lists every client that has asked for time since boot (up to 64, least recently seen dropped first): requests, typical poll interval, first/last seen, NTP version, and whether it was answered while unsynchronized.

**Firmware updates:** upload `firmware.bin` (`caesium-app-only.bin` in releases) in the Firmware section. Settings are kept. The page refuses anything that isn't an ESP32 application image, including the full USB image. After an update the new firmware is on probation: it confirms itself after 60 s of running with the network up; if it crashes first the bootloader returns to the previous version, and if the network doesn't come up within 5 minutes it rolls back by itself.

**Flashing over USB:** to update without losing settings, write only the app at 0x10000: `esptool.py --chip esp32 write_flash 0x10000 firmware.bin`. A merged full image written at 0x0 also overwrites the settings partition (0x9000) with blank padding, so use it only for a blank board or a deliberate wipe.

**Logs:** the **Logs** link at the top of the page shows the same output as the USB serial port, live, with times converted to your computer's clock. It has a filter box, pause, and a download link. The board keeps the most recent ~8 KB. The tail of the *previous* boot (~3 KB) is kept in RTC memory, which survives software restarts, crashes and watchdog resets (not power loss). Together with the restart reason, this shows what happened just before an unexpected restart. If the last restart was unexpected (crash, watchdog, brownout), the main page says so. The restart reason is also in `status.json` and the MQTT state (`reset_reason`).

**Locked out?** Connect USB at 115200 baud and type `factory-reset` (also: `status`, `reboot`).

## MQTT

When enabled, Caesium publishes (retained):

- `<base>/availability`: `online`, or `offline` as the last will
- `<base>/state`: JSON status every 30 s: source, stratum, GPS lock/fix/satellites, crystal ppm, upstream server and round trip, NTP replies and active NTP clients, uptime, IP

- `<base>/command`: publish `reboot` to restart the board (only if "Allow restart over MQTT" is on, the default)

With Home Assistant discovery on, the board appears as a device with 12 sensors (time source, stratum, synchronized, GPS locked, satellites, fix, upstream, round trip, crystal error, NTP clients active in the last hour, uptime, IP) plus a **Restart** button when remote restart is allowed. Before subscribing, Caesium clears any retained message on the command topic, so a stray retained `reboot` can't cause a reboot loop. Anyone who can publish to that topic can restart the board: use broker ACLs, or turn the option off.

## Usage

The device advertises itself via mDNS as `caesium.local`. Test with the included Python scripts:

```bash
# Single NTP query
python3 test_ntp.py caesium.local

# Stability test (60 samples, 1/sec)
python3 test_ntp_stability.py caesium.local --count 60 --interval 1
```

Or with standard tools:

```bash
sntp caesium.local
```

## Architecture

```
PPS rising edge (GPIO16)
  → ISR captures esp_timer_get_time(), sets flag
  → Also measures interval from previous PPS for crystal drift calibration

~34ms later, GPS module transmits UBX-NAV-PVT packet over UART (automatically, 1Hz)
  → checkUblox() reads UART bytes and assembles the packet
  → checkCallbacks() fires pvtCallback()
  → Callback pairs PPS timestamp with GPS epoch under spinlock
  → Smooths PPS interval via EMA for drift-compensated sub-second timing

NTP request arrives over Ethernet
  → lwIP raw UDP callback fires in tcpip_thread
  → Timestamps immediately via esp_timer_get_time()
  → Reads timeState under spinlock
  → Computes NTP response using calibrated crystal frequency
  → Sends via udp_sendto()

Hourly (in post-sync UART idle window)
  → Polls UBX-NAV-TIMELS for upcoming leap second events
  → Sets NTP leap indicator (LI=1 insert / LI=2 delete)
```

## Long-term Testing

See [TESTING.md](TESTING.md) for how to evaluate Caesium against public NTP servers using chrony on a Linux client. Includes chrony configuration, multi-day data collection, and an analysis script (`analyze_chrony.py`) that parses chrony logs and generates a comparison report.

A 28.8-day soak (4119 samples) showed no loss of sync, and left one puzzle: Caesium read 0.81 ms behind internet stratum-1 consensus. [TIMEBASE.md](TIMEBASE.md) is the investigation that resolved it, and [HANDOFF.md](HANDOFF.md) is the condensed version. Short answer: it is not the device. A validation pulse fired from the same time base that serves NTP, scoped against the PPS with a logic analyzer, put the device's own time-base error at **+5 µs** — about 160x too small to explain the gap, which is asymmetry in the shared upstream network path. Raw captures are in [data/](data/).

## Notes

- Reports Stratum 1 when GPS is locked; on loss of GPS for >5 seconds switches to the internet fallback, or unsynchronized (LI=3) if that is unavailable too
- Forwards leap second warnings from GPS to NTP clients per RFC 5905 (very difficult to test since the next second isn't till an unannounced future time, so may be buggy. Speaking of - I may have some insider info, so if you want to bet on Polymarket shoot me a DM)
- Crystal drift is measured against PPS and compensated in sub-second interpolation
- Without hardware MAC-layer timestamping, expect ~1-3ms offset on wired LAN. Measured more carefully since: the device's own contribution is bounded at **0.25 ms** by `|bias| <= delay/2`, and its time base tracks its own PPS to **5 µs**. Most of what you see beyond that is the network path, not the device
- GPS UART runs at 9600 baud (the M10 default), UBX protocol only
- If the module doesn't answer, the firmware checks the two UART wires and says why on the Logs page and in the status box (`[GPSDIAG]` lines): no signal, TX and RX swapped, a broken ESP TX wire, or an unreadable signal
- The module is configured through the u-blox Configuration Interface (VALGET/VALSET) with the v3 SparkFun library; the M10 has none of the legacy UBX-CFG-PRT/TP5 messages
- The web page's Satellites table shows, for each constellation (GPS, Galileo, BeiDou, GLONASS, QZSS, SBAS), whether it is enabled in the module, how many satellites are used in the fix, how many are heard, and their average signal strength. It comes from a UBX-NAV-SAT report every 10 s; the same mix is in `status.json` (`constellations`, `gnss_used`). It is left out of MQTT and Home Assistant, where it would change every report
- After Ethernet comes up, MQTT and the internet time fallback wait 8 s (`NETWORK_SETTLE_S`) before their first attempt, because the network can't carry traffic for the first few seconds after link-up
- I saw pretty high variability on wireless connections. Since resolved: it is the network, not the firmware. Measuring the same device over Wi-Fi vs wired gives offset sd 0.901 ms vs 0.207 ms and a delay floor of 2.80 ms vs 1.05 ms, while the device-side processing time (T3-T2) reads an identical ~26 µs on both. Use a wired client for anything you intend to trust.

## License

MIT (see [LICENSE](LICENSE))

## Dependencies

- [SparkFun u-blox GNSS v3 Arduino Library](https://github.com/sparkfun/SparkFun_u-blox_GNSS_v3)
