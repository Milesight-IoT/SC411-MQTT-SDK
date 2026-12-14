# SC411-MQTT-SDK User Manual

## Overview and Purpose

SC411-MQTT-SDK enables local applications to integrate with SC411 cameras through an existing MQTT broker. It provides standalone C++ and Python SDKs along with a ready-to-run Windows x64 GUI Demo and a Python CLI Demo. Both Demos expose the same loopback HTTP API and application MQTT wake interface.

This manual corresponds to the Demo HTTP API and SDK version **0.3.0**. See the [Specification](Specification.md) for the rated performance envelope (**128ch HTTP/HTTPS PUT** / **64ch MQTT media at 300 msg/s**) and system limits. Download `SC411-MQTT-Demo-windows-x64.zip` or `SC411-MQTT-Demo-python.zip` from GitHub Releases (or build from source), configure `config.json` as described below, and run.

- **Device discovery and status queries.** When multiple cameras report to the same broker, the Demo discovers devices automatically from their native status or alarm messages, builds a device list, and stores each device's latest status. Applications can query by device ID without managing raw MQTT topic mappings.
- **Alarm ingestion.** Dashboards or backend services can fetch per-device alarms or consume new alarms across devices using incremental `GET /v1/alarms` reads and long polling. Saving the returned `next_cursor` allows resumable reading without diffing full lists.
- **Device wake.** Operators can trigger a wake from the Windows GUI, while applications can submit wake requests via the HTTP API or application MQTT topic and track delivery status by `request_id`.
- **Snapshot and recording archival.** The SDK receives camera media reports, buffers incoming bursts in an asynchronous write queue, validates and assembles complete files, and archives them by device ID and UTC receipt time. The Demos support querying and downloading completed media, and the GUI supports opening files and saving copies. Snapshot and recording retention days and byte limits can be updated at runtime over HTTP.

```mermaid
flowchart LR
    Camera["SC411 Camera"] -->|"Status, alarms, snapshots, recordings"| Broker["External MQTT Broker"]
    Broker --> Demo["Windows GUI or Python Demo"]
    Demo -->|"Archive and retention cleanup"| Disk["Local Disk"]
    Demo <-->|"Loopback HTTP API"| App["Monitoring or Business App"]
    Demo -->|"Wake"| Broker
    Broker -->|"Wake"| Camera
```

## Installation and Configuration

1. Prepare a reachable external MQTT broker, SC411 cameras configured for native MQTT reporting, and a writable absolute storage path. Assign each camera its own native alarm root topic—for example `site/sc411/cam01` and `site/sc411/cam02`—and subscribe the Demo with `site/sc411/#`. Here `cam01` is only the MQTT topic namespace; API device IDs come from the device payload.
2. Extract the Demo ZIP, copy `config.example.json` to `config.json`, and edit the settings:
   - `broker.host`, `broker.port`, `broker.client_id`: broker hostname/IP, port, and MQTT client ID. Set `username` and `password` if required by your broker. To enable TLS, provide `broker.ca_file` and point `broker.port` to the broker's TLS listener.
   - `discovery_topic`: MQTT subscription filter covering all camera alarm root topics. The default `wake_prefix` is `SC411SensingCam`; verify it against your target SC411 firmware, or set it to an empty string `""` to disable native wake publishing.
   - `app_topic`: topic root for application-side MQTT wake requests and results. Configure broker ACLs so each camera can publish its native reporting topics and subscribe to its wake topic, while the Demo and application clients have only the topic permissions they need.
   - `storage.root_dir`: absolute directory path for archived media (escaped in JSON on Windows as `"D:\\SC411-Media"`). Set `retention_days` and `max_bytes` for both `storage.snapshot` and `storage.record`. Optionally configure `max_media_bytes`, `assembly_timeout_ms`, and `min_free_bytes`.
   - `http_upload`: optional dual-mode / AWS S3 HTTP/HTTPS `PUT` receiver configuration (`enabled`: `true`, `mode`: `"adaptive"` | `"general"` | `"aws_s3"`, `bind_host`: `"0.0.0.0"`, `port`: `0` for auto-assigned port, optional `advertise_host` / `advertise_port` / `advertise_scheme`, `request_ttl_ms`: `300000`, `cgi_timeout_ms`: `2500`, optional `tls_cert_file` / `tls_key_file`). When `advertise_host` is omitted, the SDK probes the local IPv4 route toward the camera's reported IP (from `/status`) or `broker.host`. To enable native TLS 1.2+ on the embedded `PUT` listener, set `advertise_scheme` to `"https"` and provide both PEM `tls_cert_file` and `tls_key_file`; to terminate TLS at an external reverse proxy instead, set `advertise_scheme` to `"https"` with empty cert/key paths and an explicit `advertise_host`. On shared or untrusted networks, prefer binding `bind_host` to the camera subnet interface and enabling TLS (`https`) alongside `broker.ca_file`.
   - `http.port`: loopback HTTP listen port (the example uses `8090`). Replace `http.token` with your own non-empty secret token. If running both the C++ and Python Demos simultaneously, give each instance a distinct `client_id`, `http.port`, `app_topic`, and `storage.root_dir`.

See the full sample in [config.example.json](../examples/python/config.example.json).

### Windows x64 GUI

Install the Microsoft Visual C++ x64 Redistributable, then double-click `sc411_demo.exe` to select a configuration file, or start it from PowerShell in the extracted folder:

```powershell
.\sc411_demo.exe --config .\config.json
```

Wait for cameras to send status or alarm messages, then select a device under **SC411 devices** to view its latest status and alarms. After triggering a wake, check **Recent events** for broker acknowledgment. Once media files arrive, select an item to open it, open the media folder, or save a copy via **Save media as...**. To change the storage root or quotas, edit the fields at the top of the window and click **Save and restart** (to inspect media stored under a previous root, switch back to that root). Pass `--headless` to run without a GUI window.

### Python Demo

Requires Python 3.10 or newer. The release ZIP bundles the SDK and Paho MQTT wheels for offline installation in the extracted directory:

```powershell
py -m venv .venv
$wheel = (Get-ChildItem -File 'sc411_mqtt_sdk-*.whl').FullName
.venv/Scripts/python.exe -m pip install --no-index --find-links . $wheel
.venv/Scripts/python.exe -m sc411_demo --config config.json
```

The Python Demo prints SDK events to the console; press `Ctrl+C` to exit. Pass `--headless` to suppress console event output. For building from source and direct SDK usage, see the repository [README](../README.md).

## Broker ACL and SDK Topic Allowlists

Enforce least-privilege topic allowlists on **both** the MQTT broker and the SDK so each SC411 camera, the SDK/Demo instance, and any external wake caller can access only their own permitted topics.

### 1. Broker-Side Topic Allowlist by Role

Configure access control lists (ACLs) on your MQTT broker (for example Eclipse Mosquitto, EMQX, HiveMQ, or NanoMQ) using separate accounts per role:

| Broker Account Role | Allowed `Publish (write)` Topics | Allowed `Subscribe (read)` Topics | Explicitly Disallowed |
| --- | --- | --- | --- |
| **SC411 Camera (`cam01`)**<br>Root `site/sc411/cam01`, MAC `AABBCCDDEE01` | `site/sc411/cam01`<br>`site/sc411/cam01/status`<br>`site/sc411/cam01/snapshot`<br>`site/sc411/cam01/record`<br>`site/sc411/cam01/result` *(AWS S3)*<br>`site/sc411/cam01/api/v1/downlink` *(adaptive CGI)* | `SC411SensingCam/wake/AABBCCDDEE01`<br>`site/sc411/cam01/message` *(AWS S3)*<br>`site/sc411/cam01/api/v1/uplink` *(adaptive CGI)* | Other cameras' topics, `<app_topic>/wake/*`, `#` |
| **SC411-MQTT-SDK / Demo (`sc411-sdk`)** | `SC411SensingCam/wake/+` *(discovery)* or exact `SC411SensingCam/wake/<MAC>` *(static)*<br>`site/sc411/+/message` & `+/api/v1/uplink` *(or exact per-camera in static adaptive/S3 mode)*<br>`sc411-mqtt-demo/wake/result` *(when `app_topic` is set)* | `site/sc411/#` *(discovery)* or exact per-camera `<alarm_root>{,/status,/snapshot,/record,/result,/api/v1/downlink}` *(static)*<br>`sc411-mqtt-demo/wake/request` *(when `app_topic` is set)* | Bare `#` across unrelated broker namespaces |
| **App MQTT Wake Caller (`sc411-app`)** *(optional)* | `sc411-mqtt-demo/wake/request` | `sc411-mqtt-demo/wake/result` | Camera native topics (`site/sc411/#`, `SC411SensingCam/wake/+`) |

### 2. Eclipse Mosquitto ACL Example

Disable anonymous access in `mosquitto.conf` and enable password + ACL files:

```conf
listener 8883
allow_anonymous false
password_file /etc/mosquitto/passwd
acl_file /etc/mosquitto/aclfile
```

Example `/etc/mosquitto/aclfile` granting an explicit allowlist per client:

```text
# SC411 Camera 01 (alarm root: site/sc411/cam01, MAC: AABBCCDDEE01)
user cam01
topic write site/sc411/cam01
topic write site/sc411/cam01/status
topic write site/sc411/cam01/snapshot
topic write site/sc411/cam01/record
topic read  SC411SensingCam/wake/AABBCCDDEE01

# SC411 Camera 02 (alarm root: site/sc411/cam02, MAC: AABBCCDDEE02)
user cam02
topic write site/sc411/cam02
topic write site/sc411/cam02/status
topic write site/sc411/cam02/snapshot
topic write site/sc411/cam02/record
topic read  SC411SensingCam/wake/AABBCCDDEE02

# SC411-MQTT-SDK / Demo service account
user sc411-sdk
topic read  site/sc411/#
topic write SC411SensingCam/wake/+
topic read  sc411-mqtt-demo/wake/request
topic write sc411-mqtt-demo/wake/result

# Optional application-side MQTT wake caller
user sc411-app
topic write sc411-mqtt-demo/wake/request
topic read  sc411-mqtt-demo/wake/result
```

> **Scaling to 64ch with Mosquitto `pattern` rules:** If each camera's MQTT `username` equals its 12-character uppercase MAC (e.g., `AABBCCDDEE01`) and its alarm root uses `site/sc411/<MAC>`, replace per-camera blocks with five `pattern` lines instead of maintaining 64 separate entries:
>
> ```text
> pattern write site/sc411/%u
> pattern write site/sc411/%u/status
> pattern write site/sc411/%u/snapshot
> pattern write site/sc411/%u/record
> pattern read  SC411SensingCam/wake/%u
> ```

### 3. SDK-Side Topic Allowlist Configuration

The SDK itself enforces strict topic allowlists in two ways depending on integration mode:

- **Static Device Allowlist (`Config.devices` in C++ / Python SDK):** Supply an explicit `DeviceConfig` list (`mac`, `alarm_prefix`, `wake_prefix`, optional `serial_number`). The SDK subscribes **only** to those registered `<alarm_prefix>` routes (`/status`, `/snapshot`, `/record`, plus `/result` and `/api/v1/downlink` when `http_upload` is enabled in `adaptive` mode), verifies that reported MAC/SN values match the configured device on that topic, and publishes wakes **only** to each device's `<wake_prefix>/wake/<MAC>`. Unlisted topics are never subscribed.
- **Scoped Namespace Allowlist (`discovery_topic` in Demos / SDK):** Set `discovery_topic` to a dedicated camera namespace filter such as `site/sc411/#` (never bare `#` on a shared broker). The SDK only processes messages matching `discovery_topic`, binds each `<alarm_root>` to the first valid reported MAC, rejects conflicting identities on the same root, and routes `.../result` and `.../api/v1/downlink` exclusively to matching active devices.
- **Upload Mode & Topic Switches:** Set `http_upload.mode` to `"general"` (or `http_upload.enabled` to `false`) to disable the HTTP PUT listener and `/api/v1/*`, `/message`, `/result` handling, or set `"aws_s3"` to bypass CGI probing. Set `wake_prefix` (`discovery_wake_prefix`) to `""` to block all native wake publications from the SDK, or set `app_topic` (`application_topic`) to `""` to disable `<app_topic>/wake/request` and `<app_topic>/wake/result`.

## Discovering Devices, Waking, and Downloading Media

Send HTTP requests to `127.0.0.1` from the machine running the Demo. `GET /healthz` is unauthenticated; all `/v1/*` endpoints require a Bearer token. The PowerShell example below assumes at least one camera has already reported:

```powershell
$base = 'http://127.0.0.1:8090'
$headers = @{ Authorization = 'Bearer <configured-token>' }
Invoke-RestMethod "$base/healthz"
$devices = @(Invoke-RestMethod "$base/v1/devices" -Headers $headers)
$id = [uri]::EscapeDataString($devices[0].id)
Invoke-RestMethod "$base/v1/devices/$id/status" -Headers $headers
Invoke-RestMethod "$base/v1/devices/$id/alarms" -Headers $headers
$requestId = [guid]::NewGuid().ToString()
Invoke-RestMethod "$base/v1/devices/$id/wake" -Headers $headers -Method Post `
  -ContentType 'application/json' -Body (@{request_id=$requestId} | ConvertTo-Json -Compress)
Invoke-RestMethod "$base/v1/wakes/$requestId" -Headers $headers
Invoke-RestMethod "$base/v1/media?device_id=$id&kind=snapshot" -Headers $headers
```

Pass a media item's `id` to `GET /v1/media/{id}/download` to download the file, or read it directly under `storage.root_dir` using `relative_path`. Files are archived under `<device_id>/<YYYY>/<MM>/<DD>/<HH>/<kind>/<id>.<ext>` using the UTC timestamp of the first received chunk. Auto-discovery uses the normalized MAC address as `id` and populates `serial_number` when reported by the device.

To wake a device over application MQTT, subscribe to `<app_topic>/wake/result`, then publish `{"device_id":"AABBCCDDEE01","request_id":"wake-001"}` to `<app_topic>/wake/request` with QoS 1 and `retain=false` (replace `device_id` with an ID from `/v1/devices`). Both HTTP and MQTT accept an optional `expires_at_ms` Unix epoch millisecond timestamp. `broker_acknowledged` confirms that the broker acknowledged the MQTT `PUBLISH`; verify actual camera wake-up by watching for subsequent status or media messages.

## Continuous Alarm Reading

```mermaid
sequenceDiagram
    participant A as Caller
    participant D as Demo
    A->>D: Initial GET /v1/alarms
    D-->>A: First retained page and next_cursor
    loop After processing each batch
        A->>D: Request with cursor and wait_ms
        D-->>A: New alarms and new cursor, or empty list on timeout
    end
```

Omit `cursor` on the first request. Store `next_cursor` after processing `events` and pass it on the next request. Keep `device_id` consistent across reads when filtering to a single camera. For example, pass `wait_ms=20000` with a client HTTP timeout of 25 seconds. `limit` defaults to 100 (valid range `1..500`). An HTTP `200` response with an empty `events` array on timeout is normal.

- **HTTP 410** means the Demo has restarted or the cursor has fallen behind the in-memory replay window. Re-request without `cursor` to resume from the current window and deduplicate on `(device_id, event_id)`.
- **HTTP 429** means all concurrent long-poll slots are occupied (up to 8 per Demo instance). Back off briefly and retry.
- The replay window retains at most **1,024** unique alarms in memory. Persist consumed alarms in your application if durability across process restarts is required.

## HTTP API Reference

Both the Windows and Python Demos expose the same HTTP interface at `http://127.0.0.1:<http.port>`. All `/v1/*` routes require `Authorization: Bearer <http.token>` and return HTTP `401` if missing or invalid. URL-encode path and query parameters. Timestamp fields ending in `_ms` are Unix epoch milliseconds; `wait_ms` is a duration in milliseconds. See the machine-readable schema in [openapi.json](../examples/openapi.json).

### `GET /healthz` · Check MQTT Connection and Queue Telemetry

No parameters or Bearer token required. Returns HTTP `200` with `connected` (boolean broker status) and `media_queue`:

- `pending`: chunks currently queued for the background storage writer.
- `peak_pending`: highest `pending` count observed in the current run.
- `dropped`: total incoming chunks dropped by the SDK because the queue was full.

Counts are scoped to the running SDK instance. Broker-side drops must be checked in broker logs.

### `GET /v1/devices` · List Discovered Devices

No parameters. Returns HTTP `200` with a JSON array of discovered devices (`[]` if none yet):

- `id`: public device ID used in subsequent API calls (normalized MAC for auto-discovered devices).
- `serial_number`: device-reported serial number (may be empty if not yet reported).
- `mac`: normalized 12-character uppercase hexadecimal MAC address.
- `last_seen_at_ms`: timestamp of the most recent valid message from this device.

### `GET /v1/devices/{device_id}/status` · Get Latest Device Status

Requires path parameter `device_id`. Returns HTTP `200` with `device_id`, `received_at_ms`, and `json` (the raw status JSON **string** reported by the camera; parse it if inspecting inner fields). Returns HTTP `404` if the device is unknown or has not yet reported a status message.

### `GET /v1/devices/{device_id}/alarms` · List Device Alarms

Requires path parameter `device_id`. Returns HTTP `200` with an array of alarms recorded for that device during the current Demo run (`[]` if none), or HTTP `404` if the device is unknown. Each item contains `device_id`, `event_id`, `event_type`, `received_at_ms`, and `json` (raw alarm JSON string). For incremental consumption across devices, use `GET /v1/alarms`.

### `GET /v1/alarms` · Read or Long-Poll Alarms by Cursor

Supports four optional query parameters:

- `cursor`: `next_cursor` from the previous response; omit to start from the oldest retained alarm.
- `device_id`: optional device filter; keep consistent when advancing a cursor.
- `limit`: maximum events per page (`1..500`, default `100`).
- `wait_ms`: maximum wait in milliseconds when no matching alarms are ready (`0..20000`, default `0`).

Returns HTTP `200` with `events` and `next_cursor`. Returns HTTP `400` on invalid parameters or malformed/future cursors, HTTP `410` on expired cursors, and HTTP `429` when all 8 long-poll slots are full. See [Continuous Alarm Reading](#continuous-alarm-reading).

### `POST /v1/devices/{device_id}/wake` · Submit a Wake Request

Requires path parameter `device_id` and JSON body (`Content-Type: application/json`) with non-empty string `request_id` (recommended unique per new wake) and optional integer `expires_at_ms` (`0..9007199254740991`; `0` or omitted means no expiry):

```json
{"request_id":"wake-001"}
```

Returns HTTP `202` when accepted or already broker-acknowledged, `400` on invalid payload, `404` if the device is unknown, `409` if `request_id` is already bound to another device, `410` if expired, and `503` if MQTT publishing failed or delivery is unknown. Re-submitting the same `request_id` for the same device is idempotent and returns the existing record.

### `GET /v1/wakes/{request_id}` · Query Wake Request State

Requires path parameter `request_id`. Returns HTTP `200` with `request_id`, `device_id`, `state`, `updated_at_ms`, and `error`, or HTTP `404` if not found in the current run:

- `accepted`: queued/accepted for MQTT publish.
- `broker_acknowledged`: broker acknowledged the `PUBLISH` (`PUBACK`). Watch device status/media to confirm actual camera wake-up.
- `failed`: wake request failed (see `error`).
- `expired`: request expired before publishing.
- `delivery_unknown`: connection ended or `PUBACK` deadline elapsed before confirmation.

### `GET /v1/media` · List Archived Media

Supports optional query parameters:

- `device_id`: filter by device ID.
- `kind`: `snapshot` or `record`.
- `limit` and `offset`: non-negative integers for pagination (defaults: `limit=100`, `offset=0`; `limit` up to `10000`).

Returns HTTP `200` with media metadata sorted newest-first (`id`, `device_id`, `event_id`, `kind`, `relative_path`, `source_name`, `size_bytes`, `received_at_ms`), or HTTP `400` on invalid query values.

### `GET /v1/media/{media_id}/download` · Download a Media File

Requires path parameter `media_id` from `/v1/media`. Returns HTTP `200` (`application/octet-stream`) with the raw file bytes and `Content-Disposition: attachment`, or HTTP `404` if the record or file is missing (e.g., evicted by retention/quota).

### `GET /v1/storage/quotas` · Read Active Storage Quotas

No parameters. Returns HTTP `200` with `snapshot` and `record` quota objects (`retention_days` and `max_bytes`). Each quota applies globally across all devices sharing the current storage root.

### `PUT /v1/storage/quotas` · Update Active Storage Quotas

Accepts a JSON object containing both `snapshot` and `record` quotas (`retention_days` in `1..4294967295`, `max_bytes` in `1..9007199254740991`). To update one type, read `/v1/storage/quotas` first, modify the desired field, and `PUT` both back:

```powershell
$quotas = Invoke-RestMethod "$base/v1/storage/quotas" -Headers $headers
$quotas.snapshot.retention_days = 14
$quotas.snapshot.max_bytes = 2GB
Invoke-RestMethod "$base/v1/storage/quotas" -Headers $headers -Method Put `
  -ContentType 'application/json' -Body ($quotas | ConvertTo-Json -Depth 4)
```

New limits apply immediately to subsequent writes and maintenance (lowering limits can evict existing files). Runtime updates do not persist to `config.json`; update `config.json` as well if changes must survive a restart.

## 64-Camera Pilot & Queue Monitoring

Simulated local benchmarking used 64 cameras, each generating a 1 MiB snapshot and a 1 MiB video recording every 10 seconds over QoS 1 with ~20% injected chunk retransmissions, allowing the background writer queue to drain across intervals:

- **Paced at 600 messages/sec:** Both SDKs ran 10 rounds and wrote all **1,280 files** completely with **0** SDK queue drops. C++ took **5.24–13.64 s** per round (spanning rounds under queue drain); Python took **7.89–9.01 s** per round (draining before each next round).
- **Unthrottled burst upload:** Both runs observed broker-side delivery drops; C++ completed **65/128** files and Python completed **1/128**. Rate-limit peak upload bursts or stagger camera reporting windows in production, and validate on target hardware.

During acceptance testing, monitor `media_queue` via `GET /healthz` alongside broker drop logs. After stopping traffic, wait for the queue to drain and verify completed files via `GET /v1/media`. See [Specification](Specification.md#2-rated-performance-and-capacity-specification) and [Detailed Design](Detailed-Design.md#8-64-camera-qos-1-load-test) for rated capacity and test conditions.

## Troubleshooting

- **Broker connected, but device list is empty.** Verify cameras are publishing status or alarms containing a valid MAC address, topics match `discovery_topic`, and broker ACLs permit subscription.
- **Wake failed or `delivery_unknown`.** Check `device_id`, `wake_prefix`, broker ACLs, and device subscriptions. After `broker_acknowledged`, watch for subsequent camera status or media messages.
- **Alarms appear, but media list is empty.** Confirm media reporting is enabled on the camera, each camera uses its own alarm root topic, and quota, `min_free_bytes`, `assembly_timeout_ms`, and SDK error events are healthy. Only completed and validated files enter `/v1/media`.
- **Queue is empty, yet media files are missing.** Check broker logs for delivery drops, confirm the camera sent all byte ranges, and check SDK error events for range conflicts or checksum mismatches. Graceful shutdown drains queued chunks; force-killing the process can lose buffered in-memory chunks.
- **HTTP 401 or connection refused.** Verify the actual listen port, Bearer token, and that requests originate from `127.0.0.1` on the Demo host. Ensure ports and storage roots are not already locked by another instance.
- **Connection does not recover after broker restart or network drop.** The SDK does not auto-reconnect after disconnection. Monitor `EventKind::disconnected` (or poll `GET /healthz` for `connected: false`), then call `stop()` followed by `start()` (or restart the Demo process) to reconnect.

See [Specification](Specification.md) for rated performance and system limits, [openapi.json](../examples/openapi.json) for the HTTP contract, and [Detailed Design](Detailed-Design.md) for architecture details.
