# SC411 Windows x64 Demo

The C++ Demo discovers SC411 cameras from native MQTT status and alarm messages,
shows recent devices, alarms and completed media in a Windows desktop window,
and serves the same authenticated loopback HTTP API as the Python Demo. Choose
an existing JSON file when the app opens, or pass its path on the command line.
The shared example configuration is in
[`../python/config.example.json`](../python/config.example.json).

Build this folder with the same dependency paths used for the SDK:

```powershell
cmake -S examples/cpp -B build/demo -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DSC411_MQTT_SDK_USE_LOCAL_DEPS=ON `
  -DSC411_MQTT_SDK_MOSQUITTO_ROOT=C:/deps/mosquitto `
  -DSC411_MQTT_SDK_SQLITE_ROOT=C:/deps/sqlite `
  -DSC411_MQTT_SDK_CJSON_ROOT=C:/deps/cjson `
  -DSC411_MQTT_SDK_OPENSSL_ROOT=C:/deps/openssl
cmake --build build/demo --target sc411_demo
```

Copy the sample configuration to `config.json`, fill in your broker, storage path, and HTTP token, and start the GUI or run the same service headlessly:

```powershell
Copy-Item examples/python/config.example.json config.json
build/demo/sc411_demo.exe --config config.json
build/demo/sc411_demo.exe --config config.json --headless
```

The HTTP listener binds only to `127.0.0.1`. `/healthz` is public. All `/v1`
routes require `Authorization: Bearer <http.token>`. The configured application
MQTT topic accepts wake requests on `<app_topic>/wake/request` and publishes
results on `<app_topic>/wake/result`. Device MQTT uses the SC411 native message
topics.

| Method | Route | Purpose |
| --- | --- | --- |
| GET | `/healthz` | MQTT connection and media queue statistics |
| GET | `/v1/devices` | Automatically discovered devices |
| GET | `/v1/devices/{id}/status` | Latest device status |
| GET | `/v1/devices/{id}/alarms` | Device alarm history |
| GET | `/v1/alarms?cursor=&device_id=&limit=&wait_ms=` | Replay new alarms or wait for them |
| POST | `/v1/devices/{id}/wake` | Submit a native MQTT wake request |
| GET | `/v1/wakes/{request_id}` | Read wake request state |
| GET | `/v1/media?device_id=&kind=&limit=&offset=` | List completed media |
| GET | `/v1/media/{id}/download` | Download completed media |
| GET | `/v1/storage/quotas` | Read active snapshot and recording quotas |
| PUT | `/v1/storage/quotas` | Replace both active quotas for this run |

The wake request body uses `request_id` and may include `expires_at_ms`, a Unix
timestamp in milliseconds. The UI also supports selecting a discovered camera,
submitting a wake request, opening a completed media file and opening the
configured media directory.

The alarm feed responds with `events` and `next_cursor`. Use `wait_ms=20000`
to wait up to 20 seconds or omit it for an instant read. The shared OpenAPI
document describes the cursor, filter and retention rules.

Media is written by a single background thread. Check `media_queue.pending`,
`peak_pending`, and `dropped` in `/healthz` and consult the Broker log for
delivery drops. Read the active quotas before editing them. The runtime update
applies to both media types, and a restart reloads the values in `config.json`.
