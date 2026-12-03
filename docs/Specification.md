# SC411-MQTT-SDK Specification

| Attribute | Value |
| --- | --- |
| **Product** | SC411-MQTT-SDK |
| **C++ SDK Version** | `0.2.0` (`SC411MQTTSDK::sc411_mqtt_sdk`, C++20) |
| **Python SDK Version** | `0.2.0` (`sc411-mqtt-sdk` / `sc411_mqtt_sdk`, Python ≥ 3.10) |
| **Demo HTTP API** | OpenAPI `1.3.0` (loopback `127.0.0.1`) |
| **Target Devices** | SC411 cameras using native SC411 MQTT protocol |
| **License** | MIT ([LICENSE](../LICENSE)) |

## 1. Overview and System Architecture

SC411-MQTT-SDK provides standalone C++ and pure-Python client SDKs—along with reference Windows x64 GUI/headless and Python CLI Demos—for connecting SC411 cameras through an external MQTT broker. The SDK handles native MQTT device discovery, latest status retention, deduplicated alarm feeds, wake command tracking, and asynchronous local media assembly and quota-managed archival.

```mermaid
flowchart LR
    C["64ch SC411 Cameras"] -->|"Native MQTT QoS 1 (<= 300 msg/s)"| B["External MQTT Broker"]
    B -->|"Subscribe: status, alarm, snapshot, record"| W["SDK MQTT Worker"]
    W -->|"Bounded queue (4,096 chunks / 256 MiB)"| S["Background Storage Writer"]
    S -->|"64 KiB overlap check + MD5 + Quota"| D["Local Archive and SQLite Index"]
    W -->|"Native wake (QoS 1)"| B
    W <-->|"In-memory state and alarm feed"| H["Host App SDK or Demo HTTP API (127.0.0.1)"]
```

## 2. Rated Performance and Capacity Specification

| Metric | Rated Specification | Notes |
| --- | --- | --- |
| **Concurrent Cameras** | **64 channels (`64ch`)** | Per SDK / Demo instance with independent per-camera alarm root topics |
| **Sustained Throughput** | **300 msg/s** | Native MQTT QoS 1 aggregate rate across status, alarms, and media chunks |
| **SDK Queue Loss (at Rated Load)** | **0 dropped chunks** | Bounded write queue absorbs short transmit bursts without blocking MQTT callbacks |
| **Data Integrity** | **100% byte & MD5 match** | Optional `X-File-MD5` verified before atomic promotion into archive |

### Reference Benchmark Evidence

The rated **64ch / 300 msg/s** specification is backed by local 64-camera QoS 1 stress testing against both headless Demos (Windows, Intel Core Ultra 7 255H, ~32 GB RAM, NVMe SSD, local Mosquitto broker):

- **Sustained Paced Workload (~277 msg/s average, paced at 600 msg/s bursts):** 64 independent camera clients each generated a 1 MiB snapshot and a 1 MiB MP4 recording every 10 seconds (**128 files/round**, 18 chunks/file at up to 60 KiB + ~20% QoS 1 `DUP` retransmissions = **2,766 messages/round**). Across 10 rounds, both C++ and Python Demos saved **1,280/1,280 files** with **`media_queue.dropped = 0`** and 100% MD5 verification (C++: 5.24–13.64 s/round, peak `pending` 2,622; Python: 7.89–9.01 s/round, peak `pending` 1,343).
- **Unthrottled Simultaneous Burst Behavior:** When all 64 cameras upload simultaneously without transmit pacing, broker-side delivery drops occur before reaching the SDK (C++: 65/128 files; Python: 1/128 files). Field deployments targeting 64ch should stagger camera reporting windows or pace peak publish rates at the device/broker tier, and monitor `GET /healthz` (`media_queue`) alongside broker logs.

### Recommended Host Environment (64ch / 300 msg/s)

| Resource | Recommended Minimum |
| --- | --- |
| **CPU** | x64 multi-core processor (8+ logical cores recommended when co-hosting the broker) |
| **Memory** | ≥ 16 GB RAM (32 GB recommended for co-hosted broker + 256 MiB SDK queue headroom) |
| **Storage** | Local NVMe SSD (exclusive writable directory per SDK instance) |
| **Broker** | External MQTT v3.1.1 broker sized for 64+ QoS 1 clients and 300+ msg/s fan-in |

## 3. Protocol and Functional Specifications

### MQTT Transport and Security

- **Protocol:** MQTT v3.1.1 (`libmosquitto` in C++; `paho-mqtt` `>=2.1,<3` in Python), QoS 1 subscriptions and wake publications (`retain=false`).
- **Authentication and TLS:** Optional `username`/`password`; optional TLS with `ca_file`, strict certificate verification (`CERT_REQUIRED`), and server hostname verification enabled.
- **Connection Lifecycle:** Explicit `start()` / `stop()`. The SDK does not auto-reconnect after a broker or network disconnect; applications monitor `EventKind::disconnected` (or `GET /healthz` `connected: false`) and call `stop()` followed by `start()` to reconnect.

### MQTT Topic Contract

| Direction | Topic Pattern | Payload / Behavior |
| --- | --- | --- |
| Device → SDK | `<alarm_root>` | Alarm JSON (`event_id`, `event_type`, `mac`/`mac_address`, optional `sn`/`serial_number`) |
| Device → SDK | `<alarm_root>/status` | Device status JSON (`mac`/`mac_address`, optional `sn`/`serial_number`) |
| Device → SDK | `<alarm_root>/snapshot` | Binary chunked frame or Base64 JSON snapshot |
| Device → SDK | `<alarm_root>/record` | Binary chunked frame or Base64 JSON video recording |
| SDK → Device | `<wake_prefix>/wake/<MAC>` | `"wake"` (`QoS 1`, `retain=false`); `<MAC>` is 12-char uppercase hex |
| App → SDK | `<app_topic>/wake/request` | JSON `{"device_id":"...","request_id":"...","expires_at_ms":0}` (`retain=false` only) |
| SDK → App | `<app_topic>/wake/result` | JSON wake state (`accepted`, `broker_acknowledged`, `failed`, `expired`, `delivery_unknown`) |

Legacy `/api/v1/uplink` and `/api/v1/downlink` CGI-over-MQTT topics are explicitly ignored and never published. For broker-side device/SDK ACL rules and SDK-side topic allowlists, see [User Manual — Broker ACL and SDK Topic Allowlists](User-Manual.md#broker-acl-and-sdk-topic-allowlists).

### Media Wire Formats and Archive Layout

- **Binary Chunked Format:** 4-byte unsigned length prefix (big- or little-endian) + NUL-terminated/bounded UTF-8 JSON header (`Content-Type`, `X-Event-ID`, `X-File-Name`, `X-File-MD5`, `Content-Range: start-end/total`) + raw payload bytes. Supports out-of-order, variable-size, and retransmitted chunks.
- **Whole-File JSON Format:** UTF-8 JSON object with `event_id`, `filename`, and `base64`.
- **Archive Path:** `<root_dir>/<device_id>/<YYYY>/<MM>/<DD>/<HH>/<snapshot|record>/<media_id>.<ext>` using the UTC receipt timestamp of the first chunk.

### Demo HTTP API Summary (OpenAPI `1.3.0`)

Both Demos bind exclusively to `127.0.0.1` and require `Authorization: Bearer <http.token>` on all `/v1/*` endpoints:

| Method & Route | Purpose |
| --- | --- |
| `GET /healthz` | Unauthenticated MQTT connection status and `media_queue` telemetry (`pending`, `peak_pending`, `dropped`) |
| `GET /v1/devices` | List discovered devices (`id`, `serial_number`, `mac`, `last_seen_at_ms`) |
| `GET /v1/devices/{device_id}/status` | Retrieve latest status JSON string for a device |
| `GET /v1/devices/{device_id}/alarms` | List in-memory alarms recorded for a device |
| `GET /v1/alarms` | Cursor-based incremental alarm feed and long polling (`cursor`, `device_id`, `limit`, `wait_ms`) |
| `POST /v1/devices/{device_id}/wake` | Submit idempotent native wake request with optional `expires_at_ms` |
| `GET /v1/wakes/{request_id}` | Query wake request delivery state |
| `GET /v1/media` | Filter and paginate completed media (`device_id`, `kind`, `limit`, `offset`) |
| `GET /v1/media/{media_id}/download` | Stream completed media file (`application/octet-stream`) |
| `GET /v1/storage/quotas` | Read active `snapshot` and `record` retention and capacity quotas |
| `PUT /v1/storage/quotas` | Update active `snapshot` and `record` quotas at runtime |

See [openapi.json](../examples/openapi.json) and the [User Manual](User-Manual.md) for request/response schemas and status codes.

## 4. System Limits, Buffers, and Quotas

| Parameter | Limit / Range | Scope & Behavior |
| --- | --- | --- |
| **Media Write Queue (Count)** | `4,096` chunks | Per SDK instance; full queue drops incoming chunks and increments `dropped` |
| **Media Write Queue (Bytes)** | `256 MiB` (`268,435,456` B) | Whichever limit (count or bytes) is reached first triggers drop |
| **Concurrent Incomplete Assemblies** | `256` entries | Maximum simultaneous open `.incoming/*.part` files in SQLite `assemblies` |
| **Overlap Comparison Block Size** | `64 KiB` (`65,536` B) | Streaming comparison buffer in both C++ and Python; contiguous ranges coalesced |
| **Auto-Discovered Devices Cap** | `512` devices | Hard upper bound per instance (rated production load: `64ch`) |
| **Alarm Replay Window (`get_alarm_feed`)** | `1,024` unique alarms | FIFO bounded window; expired cursors return `410 Gone` |
| **Long-Poll Waiters (`/v1/alarms`)** | `8` concurrent waiters | Excess concurrent waiters receive `429 Too Many Requests` |
| **Alarm Feed Query Bounds** | `limit`: `1..500`, `wait_ms`: `0..20,000` | Enforced by both SDK and Demo HTTP layers |
| **In-Memory Alarm & Wake Maps** | `4,096` entries each | Oldest entries evicted (in-flight wake requests protected from eviction) |
| **SDK Event Queue (`poll_events`)** | `1,024` events | Bounded FIFO; overflow emits an `EventKind::error` notice |
| **HTTP Request Body & Timeouts** | `1 MiB` body; `3–5 s` socket I/O | Protects Demo servers from slow or oversized requests |
| **Media Query Pagination** | `limit`: `0..10,000`, `offset`: `0..2^53-1` | Default `limit=100`, `offset=0` |
| **Storage Quotas (`snapshot` / `record`)** | `retention_days`: `1..4,294,967,295`<br>`max_bytes`: `1..9,007,199,254,740,991` | Independent per media type; oldest files evicted when `max_bytes` or `retention_days` exceeded |
| **Per-File & Disk Reserve Guards** | `max_media_bytes > 0`<br>`assembly_timeout_ms > 0`<br>`min_free_bytes >= 0` | Checked prior to creating new assemblies in `.incoming/` |

## 5. Security and Reliability Specifications

- **Filename Sanitization:** Only `.jpg`, `.jpeg`, `.png` (snapshots) and `.mp4`, `.mkv`, `.avi`, `.ts`, `.mov` (recordings) are preserved (lowercased); all other extensions fall back to `.jpg` or `.mp4`.
- **Path Containment & GUI Safety:** Device IDs reject path separators, reserved Windows names, and control characters. Both C++ (`resolve_under_root`) and Python (`_path`) verify every SQLite-derived path stays inside `storage.root_dir`. The Windows GUI re-verifies canonical containment, regular-file status, and allowed media extensions before calling `ShellExecuteW`.
- **Loopback HTTP Hardening:** Both Demos bind only to `127.0.0.1`, enforce constant-time Bearer token comparison (`constant_time_equals` / `hmac.compare_digest`), validate non-empty tokens at startup, preserve `+` in path segments, and enforce strict route segment bounds.
- **Process Locking & Crash Recovery:** `.sc411-media.lock` prevents concurrent SDK instances from opening the same `storage.root_dir`. Startup reconciles interrupted final renames against MD5/byte size and prunes orphaned SQLite entries.
- **Thread-Safe MQTT Execution:** The C++ SDK serializes all runtime `libmosquitto` calls onto the single `worker` thread, eliminating data races even when `libmosquitto` is built with `WITH_THREADING=OFF`.

## 6. Platform, Toolchain, and Deliverables

| Component | Target Platform | Toolchain / Dependencies | Deliverable |
| --- | --- | --- | --- |
| **C++ SDK (`0.2.0`)** | Windows x64 | MSVC C++20, CMake ≥ 3.24, Ninja, OpenSSL `3.5.10`, Mosquitto (`99fa50f`), cJSON (`c859b25`), SQLite `3.53.4` | Static library `sc411_mqtt_sdk` (`SC411MQTTSDK::sc411_mqtt_sdk`) + headers under `include/sc411_mqtt_sdk/` |
| **Python SDK (`0.2.0`)** | Cross-platform (`py3-none-any`) | Python ≥ 3.10, `setuptools >= 69`, `paho-mqtt >= 2.1, < 3` | `sc411_mqtt_sdk-0.2.0-py3-none-any.whl` |
| **C++ Demo** | Windows x64 | Links `SC411MQTTSDK::sc411_mqtt_sdk` + Win32 / Winsock2 | `SC411-MQTT-Demo-windows-x64.zip` (`sc411_demo.exe`, DLLs, config, OpenAPI, notices) |
| **Python Demo** | Cross-platform (Python ≥ 3.10) | `sc411_demo` module + offline `sc411_mqtt_sdk` & `paho_mqtt` wheels | `SC411-MQTT-Demo-python.zip` |

## 7. Related Documentation

- [Repository Overview & Build Guide](../README.md)
- [User Manual](User-Manual.md)
- [Detailed Design](Detailed-Design.md)
- [Demo OpenAPI 1.3.0 Schema](../examples/openapi.json)
- [Changelog](../CHANGELOG.md)
