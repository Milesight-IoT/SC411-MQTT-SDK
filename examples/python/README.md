# SC411 Python Demo

The Python Demo release ZIP places the native SDK wheel and Paho dependency wheel
beside this README and the sc411_demo module. From the extracted package root, create a virtual
environment, install the wheel, copy the sample configuration, and run:

    py -m venv .venv
    $wheel = (Get-ChildItem -File 'sc411_mqtt_sdk-*.whl').FullName
    .venv/Scripts/python.exe -m pip install --no-index --find-links . $wheel
    Copy-Item config.example.json config.json
    # Edit broker, discovery topic, storage path and HTTP token in config.json.
    .venv/Scripts/python.exe -m sc411_demo --config config.json

The process connects to the configured broker, discovers SC411 devices from
their native MQTT messages, and serves its HTTP API on 127.0.0.1. SDK events
appear in the console. Pass --headless to suppress the event display.

Use Python 3.10 or newer. The HTTP API supports incremental alarm reads with GET.
Python applications using the SDK directly can wait for new alarm events with
`Client.poll_events(timeout_ms=...)`.

All routes except /healthz require Authorization: Bearer <token>. The
configured application topic also accepts wake requests at
<app_topic>/wake/request and publishes results at <app_topic>/wake/result.

| Method | Route | Purpose |
| --- | --- | --- |
| GET | /healthz | MQTT connection and media queue statistics |
| GET | /v1/devices | Automatically discovered devices |
| GET | /v1/devices/{id}/status | Latest device status |
| GET | /v1/devices/{id}/alarms | Device alarm history |
| GET | `/v1/alarms?cursor=&device_id=&limit=&wait_ms=` | Replay new alarms or wait for them |
| POST | /v1/devices/{id}/wake | Wake request |
| GET | /v1/wakes/{request_id} | Wake request state |
| GET | /v1/media?device_id=&kind=&limit=&offset= | Stored media list |
| GET | /v1/media/{id}/download | Download completed media |
| GET | `/v1/storage/quotas` | Read active snapshot and recording quotas |
| PUT | `/v1/storage/quotas` | Replace both active quotas for this run |

Wake request JSON:

    {"request_id":"wake-001"}

Add expires_at_ms as a Unix timestamp in milliseconds to expire a request.

The alarm feed responds with `events` and `next_cursor`. Use `wait_ms=20000`
to wait up to 20 seconds or omit it for an instant read. The shared OpenAPI
document describes the cursor, filter and retention rules.

The background writer processes media from an in-memory queue. The
`media_queue` object in `/healthz` reports `pending`, `peak_pending`, and
`dropped`. Check the Broker log for delivery drops. To update quotas, PUT both
`snapshot` and `record` with their `retention_days` and `max_bytes`.
The changes apply during this run. A restart reloads `config.json`.
