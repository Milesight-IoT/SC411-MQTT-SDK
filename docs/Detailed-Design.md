# SC411-MQTT-SDK Detailed Design

## 1. Scope

This document describes the architecture of the C++ SDK, the pure-Python SDK, and both reference Demo applications. Devices communicate using native SC411 MQTT messages—supporting both General MQTT chunked/Base64 delivery and AWS S3 HTTP `PUT` delivery via adaptive per-event detection (`get.event.alarm.action`) or explicit mode selection. The Demos expose a loopback HTTP API for local application integration and an application-side MQTT wake interface. Rated concurrency and throughput targets (**64ch cameras / 300 msg/s**) are specified in [Specification](Specification.md).

```mermaid
flowchart LR
    Camera["SC411 Camera"] <-->|"Device native MQTT"| Broker["External MQTT Broker"]
    Broker <-->|"C++ via libmosquitto"| Cpp["C++ SDK"]
    Broker <-->|"Python via Paho MQTT"| Py["Python SDK"]
    Cpp <--> Win["Win32 GUI and C++ HTTP Server"]
    Py <--> Cli["Python CLI and HTTP Server"]
    App["Local Caller"] <-->|"Bearer HTTP"| Win
    App <-->|"Bearer HTTP"| Cli
    MqttApp["Application MQTT Caller"] <-->|"Wake requests and results"| Broker
    Cpp --> NativeDisk["C++ Media Root and SQLite"]
    Py --> PyDisk["Python Media Root and SQLite"]
```

Both SDKs run independently. The C++ SDK links `libmosquitto`, `cJSON`, `SQLite`, and `OpenSSL` (`libcrypto`); the Python SDK uses `paho-mqtt` and Python standard-library modules (`sqlite3`, `hashlib`, `json`, `http.server`). Demos handle configuration loading, UI, and HTTP adaptation, while the SDKs handle MQTT routing, device discovery, status/alarms, wake tracking, and local media storage. When running multiple instances concurrently, each instance must use its own `storage.root_dir`.

## 2. MQTT Routing and Device Identity

Let `<alarm_root>` be a camera's configured or discovered native alarm root topic:

- `<alarm_root>` receives alarm JSON payloads. The SDK extracts `event_id`, `event_type`, device ID, receipt timestamp, and raw JSON.
- `<alarm_root>/status` receives status JSON payloads. The SDK stores the latest status per device and updates `last_seen_at_ms`.
- `<alarm_root>/snapshot` and `<alarm_root>/record` receive snapshot and video media payloads in General mode.
- `<alarm_root>/message` and `<alarm_root>/result` carry `alarmUpload` PUT URLs and `alarmUploadResult` delivery reports in AWS S3 mode.
- `<alarm_root>/api/v1/uplink` and `<alarm_root>/api/v1/downlink` are used in `adaptive` mode to query `get.event.alarm.action` when a media-bearing alarm arrives, distinguishing General (`filePushMethod=0`) from AWS S3 (`filePushMethod=1`) per camera and per event type without blocking the MQTT callback loop.
- `<wake_prefix>/wake/<normalized_mac>` receives native wake commands published by the SDK (`"wake"`, QoS 1, `retain=false`). Application-side `<app_topic>/wake/request` and `<app_topic>/wake/result` topics allow external services to submit and observe wake requests.

The Demos start with an empty device registry. When a status or alarm payload carries a valid MAC address, the SDK normalizes it into a 12-character uppercase hexadecimal ID and records `sn` / `serial_number` if present. Direct SDK integration also supports static `DeviceConfig` entries selecting either MAC or serial number as the public device ID. Native wake topics always use the normalized MAC. Media payloads without embedded identity fields are attributed via their discovered or configured `<alarm_root>`; if conflicting device identities appear on the same `<alarm_root>`, the SDK rejects ambiguous identity-less media on that topic. Each camera should therefore be assigned a unique alarm root. Auto-discovery enforces a cap of 512 discovered devices per instance.

## 3. Wake Lifecycle

```mermaid
sequenceDiagram
    participant A as "GUI, HTTP, or App MQTT"
    participant S as SDK
    participant B as Broker
    participant C as SC411
    A->>S: "Submit device_id, request_id, and optional expiry"
    S->>S: "Validate device, duplicate ID, and expiry"
    alt Publishable
        S->>B: "Native wake (QoS 1)"
        B-->>S: PUBACK
        S-->>A: broker_acknowledged
        B->>C: "Deliver to subscribed camera"
        C-->>B: "Subsequent status, alarm, or media"
    else Expired or unpublishable
        S-->>A: "expired or failed"
    end
```

Within a running SDK instance, repeating `(device_id, request_id)` is idempotent and returns the existing `WakeRequest`; reusing the same `request_id` for a different `device_id` fails with a conflict error. Optional `expires_at_ms` is a Unix epoch millisecond timestamp (`0` means no expiry). Valid requests enter `accepted` and transition to `broker_acknowledged` upon receiving `PUBACK`, or `delivery_unknown` if the deadline elapses or the connection ends first. In the C++ SDK, all runtime `libmosquitto` calls (`mosquitto_publish`, `mosquitto_loop`, `mosquitto_disconnect`) are serialized onto the `worker` thread via an outbound publish queue so single-threaded Mosquitto builds (`WITH_THREADING=OFF`) remain race-free. Wake records are retained in memory (capped at 4,096 completed records) for the lifetime of the SDK instance.

## 4. Alarms and Cursor Feed

The SDK deduplicates alarms by `(device_id, event_id)` and keeps a bounded in-memory map (up to 4,096 alarms) alongside a bounded replay window of 1,024 unique alarms for `get_alarm_feed()`. `poll_events()` drains local SDK lifecycle/notification events, while `get_alarm_feed()` allows multiple independent callers to advance their own opaque cursors.

```mermaid
flowchart TD
    In["Parse query and cursor"] --> Valid{"Valid cursor?"}
    Valid -->|"Malformed, future, or expired"| Error["Return 400 or 410"]
    Valid -->|"Valid or initial read"| Match{"Matching unread alarms?"}
    Match -->|"Yes"| Page["Return page in arrival order"]
    Match -->|"No"| Wait{"wait_ms > 0 and slot free?"}
    Wait -->|"Wait"| Notify["Alarm signal or timeout"]
    Wait -->|"Slots full (8)"| Busy["Return 429"]
    Wait -->|"Immediate read"| Empty["Return empty list and cursor"]
    Notify --> Recheck{"Re-validate cursor and read"}
    Recheck -->|"Cursor expired"| Error
    Recheck -->|"New alarms"| Page
    Recheck -->|"Timed out empty"| Empty
```

Each instance allows up to 8 concurrent long-poll waiters (`wait_ms` in `0..20000`, `limit` in `1..500`). Each cursor encodes a per-run random 128-bit epoch and a monotonic sequence number; cursors from previous runs or evicted from the 1,024-event window return HTTP `410` (`AlarmCursorExpired` / `std::out_of_range`).

## 5. Media Assembly and Storage

MQTT callbacks validate routing and identity, then push raw media payloads into a bounded in-memory queue (up to 4,096 chunks or 256 MiB total payload, whichever is reached first). A single background writer thread drains the queue sequentially; when full, newly arriving chunks are dropped, counted in `media_queue.dropped`, and reported once via an SDK error event. Graceful `stop()` finishes MQTT teardown first, drains all queued chunks, and closes SQLite.

```mermaid
flowchart TD
    Receive["Receive media payload and resolve device/kind"] --> Queue["Enqueue into bounded write queue"]
    Queue --> Parse["Writer parses JSON or binary chunk"]
    Parse --> Check["Check metadata, range, free space, and assembly cap"]
    Check --> Part["Write range to .incoming part file and coalesce ranges"]
    Part --> Complete{"All bytes received?"}
    Complete -->|"No"| Next["Wait for remaining chunks"]
    Complete -->|"Yes"| Digest["Verify optional X-File-MD5 (case-insensitive)"]
    Digest --> Quota["Enforce per-kind max_bytes by evicting oldest"]
    Quota --> Final["Atomically move to archive path and insert into SQLite"]
    Final --> Ready["Emit media_ready; available for list and download"]
```

Media payloads enter the same SQLite `media` index and archive layout through two ingestion paths:
1. **General MQTT (`ingest`):**
   - **Binary chunked:** 4-byte header length (big- or little-endian), UTF-8 JSON header (`Content-Type`, `X-Event-ID`, `X-File-Name`, `X-File-MD5`, `Content-Range: start-end/total`), and raw chunk bytes. Supports variable-length, out-of-order, and duplicate retransmitted fragments.
   - **Whole-file JSON:** `event_id`, `filename`, and `base64` fields.
2. **AWS S3 HTTP/HTTPS PUT (`ingest_file`):**
   - An embedded HTTP/HTTPS `PUT /sc411-put/<token>` listener (`src/put_listener.h`, `src/put_listener.cpp`, `python/put_listener.py`, optional TLS 1.2+ via OpenSSL `SSL_CTX` / Python `ssl.SSLContext` when `tls_cert_file` and `tls_key_file` are configured) reserves single-use 128-bit CSPRNG tokens with TTL (`request_ttl_ms`) when `filePushMethod = 1` (or `mode = aws_s3`).
   - Camera uploads with `Content-Length` (and optional `Expect: 100-continue`) stream into `.incoming/put-<token>.part` while computing streaming MD5 in a bounded 32-worker pool with fixed per-worker buffers, then commit atomically through `Storage::ingest_file` under `storage_mutex` using SQLite WAL (`PRAGMA synchronous=NORMAL`), O(1) in-memory quota accounting, bounded `created_dirs_` cache (`4096` entries), and `EventKind::media_ready` notification. All upload queues, active targets, and per-alarm snapshot extraction counts (`<= 32`) are hard-bounded, and adaptive CGI queries coalesce identical in-flight requests with short offline-timeout backoff. Failed `alarmUploadResult` messages cancel uncommitted/active tokens so cancelled uploads cannot be resurrected or re-committed.

Before writing an overlapping chunk to `.incoming/<hash>.part`, both C++ and Python read and compare overlapping byte ranges in **64 KiB** chunks, rejecting conflicting data, and coalesce contiguous/overlapping intervals in `assemblies.ranges`. When a non-conflicting duplicate chunk is already fully covered by `assemblies.ranges`, both SDKs return immediately after overlap verification, skipping redundant `.part` disk writes and SQLite `UPDATE` transactions. Concurrent incomplete assemblies are capped at 256, and `min_free_bytes` is checked prior to inserting a new assembly. Filenames are sanitized against a strict allowlist (`.jpg`/`.jpeg`/`.png` for snapshots; `.mp4`/`.mkv`/`.avi`/`.ts`/`.mov` for recordings, defaulting to `.jpg`/`.mp4` otherwise), and all SQLite-derived paths are verified to stay within `storage.root_dir`.

Archive layout is `<root>/<device_id>/<YYYY>/<MM>/<DD>/<HH>/<snapshot|record>/<media_id>.<ext>` using the UTC timestamp of the first received chunk. An OS file lock (`.sc411-media.lock`) prevents multiple processes from opening the same root concurrently. On startup, `Storage` reconciles interrupted renames and removes stale index entries. Both SDKs expose `get_storage_quotas()` and `set_storage_quotas()`, updating the active storage quotas under lock coordination without rewriting `config.json`.

## 6. Public Interfaces and Entry Points

- **SDK API:** `Client` lifecycle, status/alarm queries, wake requests, event polling, media filtering/retrieval, and quota management are defined in [include/sc411_mqtt_sdk/client.h](../include/sc411_mqtt_sdk/client.h) and [python/client.py](../python/client.py).
- **HTTP API:** `GET /healthz` exposes broker connection status and `media_queue` telemetry (`pending`, `peak_pending`, `dropped`). All `/v1/*` routes require `Authorization: Bearer <http.token>` (verified in constant time). See [examples/openapi.json](../examples/openapi.json) (API version `0.3.0`).
- **Demos:** Both Demos bind exclusively to `127.0.0.1` and are implemented in [examples/cpp/http_server.cpp](../examples/cpp/http_server.cpp), [examples/cpp/main.cpp](../examples/cpp/main.cpp), and [examples/python/sc411_demo/app.py](../examples/python/sc411_demo/app.py).

## 7. Verification

The independent build scripts execute 9 C++ CTest cases (`tests/native_smoke.cpp`, including `dual-push`, `aws-s3`, `general`, and `https-s3`), 15 Python storage/validation unit tests (`tests/python_storage_test.py`), and 10 installed-wheel MQTT/TLS/HTTPS/burst tests (`tests/python_smoke.py`). Both packaged Demos are verified end-to-end against an isolated ACL-enabled Mosquitto broker via [tests/demo_smoke.py](../tests/demo_smoke.py), covering dual-camera discovery, dual-push General/AWS S3 switching, alarm cursors, long-poll timeout and 8-slot concurrency limits, restart cursor invalidation (`410`), dynamic quotas, wake requests, and media downloads. Always validate end-to-end behavior against target SC411 camera firmware before field deployment.
