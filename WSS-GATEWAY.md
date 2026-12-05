# Direct WSS gateway — Meshtastic 2.7.15

This branch stays on the existing `custom-2.7.15` base. Neither Meshtastic nor
ESP32 SDK dependencies are upgraded. The gateway uses `AUTH_GATEWAY`, not
MQTT, to communicate with MVT_Relay.

### Primary channel key in the room

Heltec V3 firmware 2.7.15.05.12 adds **Primary channel key · WSS** in LoRa Radio Status.
The room owner can read the gateway's saved LoRa key and reveal it on demand. To
replace it, enter a 16- or 32-byte Base64 key, or choose the public Meshtastic
default (`AQ==`). Confirm the change, then save. Other radios on the primary
channel need the same key for channel messages. Secondary channels that inherit
their primary key follow the primary key automatically.

The gateway checks the saved channel slot and previous key before writing. A
change made by another configurator prompts a fresh read. If confirmation is
lost, read the gateway again. The room sends key results only to the owner who
requested them. The separate **Private messages · Public keys** section handles
recipient identity. Existing firmware can still be configured over USB.

## Build and configure

```powershell
platformio run -e heltec-v3
```

The existing Heltec V3 environment enables `HAS_MVT_WSS_GATEWAY=1` and excludes
MQTT/WebServer. Configure its existing MQTT settings through the Meshtastic
client (they are reused for WSS, no broker is started):

- `enabled`: enable the direct gateway.
- `username`: Room ID of an already created portal room.
- `password`: that room's Relay Key.
- `address`: empty for `wss://movetain.app/ws`, or a full `wss://host/ws` URL.

Only encrypted `wss://` connections are accepted. The server certificate and
hostname are verified against the included ISRG Root X1 certificate, downloaded
from `https://letsencrypt.org/certs/isrgrootx1.pem`. A separately hosted portal
using a different CA needs its corresponding root certificate in `MvtRootCA.h`.
WiFi NTP/GPS must provide system time for TLS certificate validity checks; the
Relay heartbeat ACK additionally supplies the clock used for portal events.

A rejected key, missing/blocked room or replacement by another gateway stops
reconnection. Change the credentials or disable/enable the gateway to retry.
A normal network loss reconnects automatically and replays cached data only
following `AUTH_GATEWAY_SUCCESS`.

## Supported room gateway protocol

| Portal command/event | Gateway behavior |
| --- | --- |
| `AUTH_GATEWAY_SUCCESS` | Start authenticated session and replay node/waypoint state |
| `GATEWAY_HEARTBEAT_ACK` | Synchronize Unix time; heartbeat every 15 seconds |
| `CMD_TX_LORA_CHAT` | MV binary port 256, correct recipient/channel/packet ID/SOS and sender |
| `CMD_TX_LORA_WAYPOINT` | MV binary point/target, correct recipient, coordinates, comment, altitude |
| `WAYPOINT_DELETED` | Remove cached point and queued attachments; no replay resurrection |
| `CMD_REFRESH_GATEWAY` | Current gateway telemetry and state refresh |
| `CMD_PING_NODE` | Correlated device telemetry request, or fresh MV beacon for a virtual node |
| `CMD_POLL_ENV` | Correlated environment telemetry request |
| `CMD_TRACEROUTE` | Actual RouteDiscovery request and measured route/SNR response |
| `ERROR` / administrative close | Handle authentication failure, replacement and restriction |

Incoming ordinary Meshtastic text, position, user information, device/environment/
air-quality/health telemetry and waypoint packets are bridged. MV beacons, chat,
SOS, target points, beacon stop, optional altitude and heart rate are decoded.
Native and virtual node keys are distinct (`!xxxxxxxx` / `!xxxxxxxx_mv`).

Delivery statuses are `SENT` for broadcast dispatch, `AWAITING_ACK` for a direct
message, `DELIVERED` only for a routing ACK from the intended recipient with
matching request ID and destination, `FAILED` for an explicit error, and
`UNCONFIRMED` for an ACK timeout. Late recipient ACKs can recover the status for
10 minutes. A relay or gateway's own success is never delivery proof.

Radio frames are limited to 233 bytes. Oversized UTF-8 is rejected rather than
silently truncated. JSON is serialized/parsed using cJSON. WebSocket SDK buffer
chunks are assembled before parsing, control frames are excluded and malformed/
oversized frames fail closed. Mesh commands run on the cooperative mesh thread;
WebSocket callbacks only enqueue input.

Replay is bounded in RAM: 96 node records, 64 points, 32 unsent events, 16 active
requests and 64 late ACK records. Standard nodes are also rebuilt from NodeDB.
The oldest buffered event is dropped with a warning on overflow. These buffers
survive a connection loss, not a reboot. Replay uses incremental `NODE_UPDATE`
messages so a partial local cache cannot erase existing portal tracks/nodes.
Track recording remains server-side and receives the corrected Unix timestamps.
The separate Android `phone_sync` role (photos and phone cloud files) is not a
radio gateway protocol and remains provided by the Android app.

## Verification

Compared with MVT_Relay commit `dc0be624671686b239cd39c0977925a08591f62e`
(13 October 2026). Host tests compile the actual `MvtWssGateway.cpp` with
radio/socket adapters, actual generated **2.7.15** protobuf types and nanopb,
and cJSON. They check address/ID/channel, escaping/UTF-8, deduplication, recipient
ACK binding, wrong/late ACK, timeout, radio failure, correlated diagnostics,
traceroute SNR, MV data, offline replay, point deletion, chunked input and gateway
replacement. Golden MV bytes are generated by the current portal's encoder.
The integration test runs that Relay's real WebSocket server against isolated
storage with mock signed authentication, never a production room.

For Windows host tests, place Zig 0.13.0 in `.tools/`, cJSON 1.7.19 source/header
in `.tools/cjson/`, install Node.js and Python, and run a PlatformIO build first
(to populate the pinned nanopb dependency). With a checkout of the current Relay:

```powershell
python tests/wss/run.py --zig .tools/zig-windows-x86_64-0.13.0/zig.exe --relay ../
```

Compilation logs, vectors and actual firmware events are stored under
`.tools/wss-tests/`, which is ignored by Git. Real radio range, WiFi/TLS on the
physical board and end-to-end LoRa delivery still require a hardware run.

## Compact OLED (64x32)

The direct gateway uses two pages, switched with the existing USER button:

- Main page: `R:<Room ID>`, `WIFI:OK/OFF`, and `WSS:<state>`. Room IDs longer
  than eight characters scroll through the full ID. Relay Key is never rendered.
- Statistics: battery/USB, known radio node count excluding the gateway, and
  actual RadioLib RX/TX counters. An unset radio region shows `REG:UNSET` instead
  of the node count; configure the region through the Meshtastic USB client.

The fixed 5x7 ASCII font fits three rows without the ordinary Meshtastic header
or navigation overlay. WSS states distinguish `OK` (authenticated), `AUTH`,
`OFF`, `WAIT`, `SETUP`, `BADKEY`, `NOROOM`, `BLOCK`, `TAKEN`, `BADURL` and `FAIL`.
All other display geometries retain their normal UI.

The boot loop observed on the first 64x32 board boot with region UNSET exposed
an out-of-bounds array in the legacy onboarding notification. It allocated line
pointers for visible rows then copied all four heading rows, overwriting the
array/null sentinel. Notification buffers now include every copied row and
bounded traversal; long selectable labels are formatted with an explicit limit.
Compact mode bypasses the large onboarding overlay and invisible legacy menus.
The native regression compiles the actual notification functions with a display
adapter and exercises the 64x32 welcome banner, options, long labels and missing
sentinel. Run it after the host WSS tests:

```powershell
python tests/wss/banner_regression.py .tools/zig-windows-x86_64-0.13.0/zig.exe
```

## Flashing the standalone factory image

Do not upload the standalone `.factory.bin` to Meshtastic Web Flasher's legacy
clean-install path: it reuses a selected raw file for firmware, OTA and filesystem
writes. A 1.8MB factory image written to filesystem offset `0x670000` overruns
8MB flash and can overwrite the bootloader. Use ESP Tool/esptool to write the
factory file **once at `0x0`**, with DIO, 80MHz and 8MB settings. A release zip for
Meshtastic Web Flasher requires separate correctly named firmware/OTA/filesystem
assets; the standalone factory file is not that zip.

## Movetain startup and connection messages

The compact OLED shows the portal mountain mark and Movetain wordmark for two
seconds before opening the status page. The 256-byte bitmap is generated from
`src/graphics/assets/movetain-mark.svg` and `movetain-wordmark.svg`, copied from
the portal `public/logo/logom.svg` and `textlogo.svg`. Regenerate from the repo
root with `node tests/wss/build_logo.cjs` and the `sharp` package available.

The final row uses readable messages that fit ten characters:

| Message | Meaning |
| --- | --- |
| SET ROOM / SET KEY | Missing Room ID / Relay Key |
| NO WIFI | Gateway waiting for Wi-Fi |
| WSS:RETRY | No WSS connection; automatic connection attempts |
| WSS:AUTH / WSS:OK | Authenticating / authenticated |
| BAD KEY / NO ROOM | Portal rejected key / room does not exist |
| OTHER GW / BLOCKED | Another gateway replaced this one / access restricted |
| BAD URL / AUTH ERROR / DATA ERROR | Invalid WSS URL / authentication failure / invalid incoming frame |

Wi-Fi shows OFF when disabled and WAIT when enabled but disconnected. WAIT
alone cannot identify a wrong Wi-Fi password, unavailable AP, or signal loss.
The Relay Key is never displayed. Other display sizes keep their original boot UI.

WSS builds accept the MQTT configuration fields through the USB admin protocol
without invoking MQTT broker validation. This is necessary for the WSS address,
Room ID and Relay Key to persist when MQTT itself is excluded. The stock client's
MQTT connection-test button does not validate the direct WSS gateway; use the
OLED authenticated `WSS:OK` status and the gateway's portal connection instead.

The USER button cycles through six compact pages: room/WSS status,
battery/known nodes/radio counters, Wi-Fi SSID and complete IPv4 address,
radio preset/frequency/effective hops, internal RAM FREE/MIN/BLOCK,
then mountain mark with HH:MM and DD.MM.YYYY. Every five seconds the clock
alternates with UPTIME (days and HH:MM since boot); it works without clock sync
and uses the 64-bit boot timer. The battery row alternates between BAT percent
and VLT voltage; unavailable battery voltage shows VLT:--. Long SSIDs scroll. IPv4 is
split after the second octet across two rows; all four octets are shown.
Disconnected Wi-Fi shows NO WIFI / IP:--. The clock uses the device timezone
and displays TIME:WAIT until a valid clock is available; room coordinates
are not used to infer timezone.

## Gateway parity and radio polling

### Atomic owner-state persistence

Backported Meshtastic firmware PR #9296 while retaining the 2.7.15 base:
`SafeFile::close()` replaces the old file with a single rename instead of
deleting it first. This closes the missing `/prefs/device.proto` window that
can reset owner names after an interrupted write. Existing preferences and
their protobuf formats are unchanged.

`tests/wss/safefile_regression.py PATH_TO_ZIG` compiles the production code
with an in-memory ESP32 filesystem adapter. It reproduces the old missing-file
failure, injects resets at each operation boundary, and checks failed rename,
corrupt temporary readback and repeated owner saves. This is fault simulation,
not a physical power-cut test on the device.

Direct WSS uses one persisted Meshtastic LoRa hop limit for autonomous device
packets and portal packets. Portal changes save device configuration without
rebooting. Refresh/reconnect Meshtastic to read the changed setting. On WSS
reconnect the device is authoritative; an older portal limit is not reapplied.
Device-side changes appear on the next heartbeat (up to 15 seconds).

Gateway metadata includes `longName`, `shortName`, `gatewayType=WSS`, real
`frequency` from RadioInterface::getFreq(), primary channel name/index and TX
state. The board still uses Meshtastic 2.7.15 and the existing ESP32 SDK.

Native ping queues NodeInfo only when the name is unknown, then Position and
DeviceMetrics. Independent packet IDs, peer/destination checks and preset/hop
based spacing keep late replies valid for 120 seconds. Replies update the node
independently; `positionReceived`, `telemetryReceived` and `nodeInfoReceived`
report what actually answered. A virtual node uses a position query for its MV
beacon. A battery/NodeInfo response is not GPS confirmation. Empty Position
responses set gpsFix=false without deleting the last known coordinates.

The initial/reconnect snapshot sends every non-ignored NodeDB peer, including
peers without coordinates, and excludes the gateway's HOST entry. Native cache
duplicates are skipped. Original last_heard is retained; unknown time stays 0.
Snapshot dispatch and individual ping packet IDs/ports are logged without keys.
