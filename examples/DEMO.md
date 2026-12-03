# SC411 MQTT Demo

Both demos connect to your MQTT broker, discover SC411 devices when they report,
and expose the same loopback HTTP and application MQTT interfaces.

## Configure and start

1. Copy `config.example.json` to `config.json`. Enter the broker address and
   credentials, set an absolute writable storage root, and replace the sample
   HTTP token. Use a different MQTT client ID, HTTP port, application topic, and
   media root if both demos run simultaneously.
2. Configure each camera with its own native alarm root. Place those topics under
   one broker namespace and set `discovery_topic` to that namespace followed by
   `/#`. The demo registers a device when it sees a qualifying status or alarm.
   Media that does not carry a device identity uses the camera's discovered
   alarm root.
3. For C++, extract the ZIP and run
   `.\sc411_demo.exe --config .\config.json` from PowerShell. Omit GUI with
   `--headless`. The desktop window can save the media root and the two sets of
   capacity and retention settings to the configuration file. Select a device
   to see its latest status and alarms, or wake it and check the broker result
   in Recent events. Select media to open it or save a copy. This build
   requires the Windows x64 Microsoft Visual C++ runtime.
   For Python, install the SDK wheel and run `python -m sc411_demo --config config.json`
   from the Python example directory.

The default wake prefix follows the SC411 V1.2 native wake route. To disable
wake publishing for an unvalidated firmware, set `wake_prefix` to an empty string.
Broker acknowledgment confirms publication to the broker. Use a fresh device
status or media as separate evidence of device activity.

## Call the API

The bundled `openapi.json` describes the HTTP interface. Set the authorization
header to the token in the configuration:

```powershell
$base = 'http://127.0.0.1:8090'
$headers = @{ Authorization = 'Bearer <configured-token>' }
Invoke-RestMethod "$base/healthz"
Invoke-RestMethod "$base/v1/devices" -Headers $headers
Invoke-RestMethod "$base/v1/devices/<device-id>/alarms" -Headers $headers
Invoke-RestMethod "$base/v1/devices/<device-id>/wake" -Headers $headers -Method Post `
  -ContentType 'application/json' -Body '{"request_id":"example-1"}'
Invoke-RestMethod "$base/v1/wakes/example-1" -Headers $headers
Invoke-RestMethod "$base/v1/media?device_id=<device-id>" -Headers $headers
Invoke-WebRequest "$base/v1/media/<media-id>/download" -Headers $headers -OutFile media.bin
```

### Read new alarms

Both demos support authenticated `GET /v1/alarms`. Omit `cursor` to read from
the start of the retained window. Process each response's `events` and keep
its `next_cursor` for the next request. Optionally use `device_id` to filter
by camera and keep that filter consistent for subsequent reads.

```powershell
$page = Invoke-RestMethod "$base/v1/alarms?limit=100" -Headers $headers
$page.events
$cursor = [uri]::EscapeDataString($page.next_cursor)
$page = Invoke-RestMethod "$base/v1/alarms?cursor=$cursor&wait_ms=20000" `
  -Headers $headers -TimeoutSec 25
$page.events
```

`wait_ms=0` returns immediately. Positive waits end when a matching alarm is
available or after the requested time, up to 20 seconds. An idle timeout returns
HTTP 200 with an empty `events` list. The Demo retains the latest 1,024 unique
alarms in memory for this feed. Each caller tracks its own cursor. HTTP 410 means
the cursor belongs to another Demo run or is older than the retained window.
Reconnect without a cursor to read the current window. HTTP 429 means all
eight long-poll slots are in use.

### Monitor media ingest

`GET /healthz` includes `connected` and `media_queue`. Check `pending`,
`peak_pending`, and `dropped` for the SDK's waiting chunks, queue high-water
mark, and full-queue drops. The in-memory queue holds up to 4,096 chunks or
256 MiB of payload, whichever is reached first. The background writer finishes
media after the MQTT callback returns. Check the Broker logs for delivery drops
and `GET /v1/media` for completed files. Graceful shutdown drains accepted
chunks before closing storage.

### Change storage quotas

Use `GET /v1/storage/quotas` to read the active snapshot and recording quotas.
Send both objects to `PUT /v1/storage/quotas` with positive integer
`retention_days` and `max_bytes` values. Both routes require the Bearer token.
The update takes effect for the running Demo. Lower limits can remove existing
files during storage maintenance. A restart reloads `config.json`.

### Send a wake request over MQTT

Publish application wake requests at `<app_topic>/wake/request`. Subscribe to
`<app_topic>/wake/result` for the wake state. Use QoS 1 and publish requests
without retain. The request is JSON with `device_id`, `request_id`, and optional
`expires_at_ms` (UTC epoch milliseconds). Application results include those
device and request IDs, the wake state, `updated_at_ms`, and `error`.

Allow cameras to publish their native topics and subscribe to their own native
wake route. Restrict application clients to the application request/result
topics. The demos use the native SC411 MQTT protocol on the device side.
