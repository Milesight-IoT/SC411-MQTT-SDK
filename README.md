<div align="center">

# SC411-MQTT-SDK

**Independent C++20 and Python SDKs for the [Milesight SC411](https://www.milesight.com/security/product/ai-pid) 4G Solar-powered Perimeter Sensing Camera.**

<p align="center">
  <a href="https://www.milesight.com/security/product/ai-pid">
    <img src="docs/assets/sc411-hero.png" alt="Milesight SC411 4G Solar-powered Perimeter Sensing Camera" width="260" />
  </a>
</p>

[![SDK Version](https://img.shields.io/badge/SDK-v0.3.0-blue.svg)](CHANGELOG.md)
[![Demo REST API](https://img.shields.io/badge/Demo%20REST%20API-v0.3.0-teal.svg)](examples/openapi.json)
[![Rated Throughput](https://img.shields.io/badge/Rated-64ch%20%C2%B7%20300%20msg%2Fs-brightgreen.svg)](docs/Specification.md)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)](include/sc411_mqtt_sdk/client.h)
[![Python](https://img.shields.io/badge/Python-3.10%2B-3776AB.svg)](pyproject.toml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

[About SC411](#about-milesight-sc411) · [Core Features](#core-features) · [Architecture](#architecture) · [Quick Start](#quick-start) · [Specifications](#specifications-at-a-glance) · [Documentation](#documentation)

</div>

---

`SC411-MQTT-SDK` provides matching C++20 and pure-Python implementations of the SC411 native MQTT protocol over an external MQTT broker. It handles QoS 1 remote wake commands, device status tracking, real-time alarm ingestion, and MD5-verified chunked media storage with per-root SQLite indexing and retention quotas.

## About Milesight SC411

The [**Milesight SC411**](https://www.milesight.com/security/product/ai-pid) is a wireless **4G Solar-powered Perimeter Sensing (AI PID) Camera** built for off-grid outdoor perimeters—such as construction sites, railways, airports, farms, and remote infrastructure—without fixed power or wired networks. It pairs **PIR + AOV + on-edge AI** tri-sensing intrusion verification with low-power 4G LTE operation and delivers alarms, 4MP snapshots, and event clips directly over **MQTT(S)**.

| Dimension | Highlights |
| --- | --- |
| **Tri-Sensing & Optics** | PIR + AOV + on-edge AI human filtering (up to 30 m optimal range); 4MP (`2688×1520`) `1/1.8"` CMOS, `4 mm F1.0` lens, 850 nm IR strobe |
| **Evidence & Alert Actions** | Pushes 1–5 snapshots, 2–5 s video clips, or snapshot + clip via **MQTT(S)**, HTTP(S), or SMTP; microSD local storage up to 1 TB; audio-out deterrence |
| **Off-Grid Power & Wake-Up** | Built-in `46.8 Wh` (`7.2 V / 6400 mAh`) battery, Type-C (`5 V`), optional solar power systems (`S100B55` / `S100B96`); **ActiveGuard** (`2.70 Wh/day`), **EcoSnap** (`1.29 Wh/day`), and **Standby** (`0.94 Wh/day`) modes with **MQTT remote wake-up** |
| **Connectivity & Protection** | Built-in 4G LTE (Nano SIM) & Wi-Fi AP/STA, high-accuracy GPS, active tamper detection, **IP67** weatherproof (`-20 °C` to `60 °C` discharging), GDPR-ready |

<p align="center">
  <img src="docs/assets/sc411-alert-workflow.png" alt="Milesight SC411 AI Intrusion Detection and MQTT(S) Alert Workflow" width="100%" />
</p>

## Core Features

| Area | Capability |
| --- | --- |
| **Dual Native SDKs** | Independent C++20 (`libmosquitto`, SQLite, OpenSSL) and Python 3.10+ (`paho-mqtt`, stdlib `sqlite3`) implementations sharing identical protocol, HTTP upload listener, and storage semantics. |
| **Wake, Status & Alarms** | QoS 1 wake publishing with broker `PUBACK` tracking, live device online/status state, and incremental or long-polling alarm consumption. |
| **Adaptive General & AWS S3 Media Ingestion** | Automatically adapts per camera between General MQTT chunk/base64 push (`filePushMethod=0`) and AWS S3 presigned HTTP `PUT` upload (`filePushMethod=1`, `get.event.alarm.action` + `alarmUpload` + `alarmUploadResult`), backed by an embedded HTTP `PUT` listener, MD5 deduplication, per-root SQLite indexing, and independent snapshot/record quotas under `<root>/<SN-or-MAC>/<YYYY>/<MM>/<DD>/<HH>/<kind>/<id>.<ext>`. |
| **Security & Topic Governance** | TLS CA and hostname verification, single-use random `PUT` tokens, strict storage path/extension containment, bounded in-memory queues, and documented broker ACL & SDK topic allowlists. |
| **Reference Demos & REST API** | Ready-to-run Windows x64 C++ (desktop GUI + headless) and Python services exposing the same local REST API (`0.3.0`) and application MQTT bridge. |

## Architecture

```mermaid
flowchart LR
    Cam["SC411 Cameras"]
    Broker["External MQTT Broker"]
    subgraph SDK["SC411-MQTT-SDK (C++20 or Python)"]
        MQTT["MQTT Client"]
        PUT["Embedded HTTP/HTTPS PUT Listener"]
        Store["Local Media Store & SQLite Index"]
        MQTT -->|"Assemble General MQTT media"| Store
        PUT -->|"Stream and archive uploads"| Store
    end
    Cam <-->|"Native MQTT · QoS 1"| Broker
    Broker <-->|"Wake, status, alarms, media and upload coordination"| MQTT
    Cam -->|"AWS S3 mode · Direct HTTP/HTTPS PUT"| PUT
    MQTT <-->|"Device state, alarms and wake commands"| App["Host Application or Demo REST API (0.3.0)"]
```

In General mode, snapshots and clips travel through the MQTT broker. In AWS S3 mode, the SDK sends single-use upload URLs over MQTT and the camera uploads files directly to the SDK's embedded listener. Adaptive mode queries the camera's alarm action settings over MQTT to select the media path for each media-bearing alarm. Both paths archive media in the same local store and SQLite index.

## Quick Start

### Python SDK (`0.3.0`)

Requires Python 3.10+:

```bash
python -m pip install .
```

```python
from sc411_mqtt_sdk import Client, Config, DeviceConfig

config = Config()
config.broker.host = "127.0.0.1"
config.broker.client_id = "sc411-python-example"

device = DeviceConfig()
device.mac = "00:11:22:AA:BB:CC"
device.alarm_prefix = "tested-alarm-prefix"
device.wake_prefix = "tested-wake-prefix"
config.devices = [device]

config.storage.root_dir = r"D:\SC411-Media"
config.storage.snapshot.retention_days = 7
config.storage.snapshot.max_bytes = 1 << 30
config.storage.record.retention_days = 7
config.storage.record.max_bytes = 8 << 30
config.storage.max_media_bytes = 128 << 20
config.storage.assembly_timeout_ms = 30_000

with Client(config) as client:
    while not client.connected():
        for event in client.poll_events(timeout_ms=1000):
            if event.kind.name in {"error", "disconnected"}:
                raise RuntimeError(event.detail)
    print(client.wake(client.list_devices()[0].id, "example-1").state)
```

### C++20 SDK (`0.3.0`) & Demos (Windows x64)

From an MSVC x64 developer shell with CMake, Ninja, and Strawberry Perl:

```powershell
pwsh -File cmake/build_openssl.ps1
pwsh -File cmake/build_mqtt_dependencies.ps1
pwsh -File cmake/build_independent_sdk.ps1   # Builds C++ SDK, Python wheel, and runs test suites
pwsh -File cmake/build_demos.ps1             # Packages C++ & Python demos and runs smoke tests
```

For custom local CMake dependencies, TLS setup, reconnect handling, and demo usage, see the [User Manual](docs/User-Manual.md) and [Demo Guide](examples/DEMO.md).

## Specifications at a Glance

| Item | Value |
| --- | --- |
| **Target Device** | [Milesight SC411](https://www.milesight.com/security/product/ai-pid) 4G Solar-powered Perimeter Sensing Camera (PIR + AOV + Edge AI) |
| **Rated Capacity** | 128 cameras with HTTP/HTTPS PUT media or 64 cameras with MQTT media · 300 msg/s sustained MQTT throughput ([Specification](docs/Specification.md)) |
| **SDK Versions** | C++ `0.3.0` (`SC411MQTTSDK::sc411_mqtt_sdk`) · Python `0.3.0` (`sc411-mqtt-sdk`, `py3-none-any`) |
| **Demo REST Interface** | API version `0.3.0` ([OpenAPI schema](examples/openapi.json)) |
| **Reconnect Policy** | Explicit application-driven reconnect on `disconnected` event or `/healthz` (`connected: false`) |

## Documentation

| Document | Description |
| --- | --- |
| [Technical Specification](docs/Specification.md) | Rated camera capacity for both media paths, MQTT throughput, storage and security requirements |
| [User Manual](docs/User-Manual.md) | Installation, configuration, HTTP API, 64-camera deployment, and troubleshooting |
| [Broker ACL & Topic Allowlists](docs/User-Manual.md#broker-acl-and-sdk-topic-allowlists) | Least-privilege MQTT broker ACLs for SC411 devices and SDK/demo clients |
| [Detailed Design](docs/Detailed-Design.md) | Native protocol mapping, threading/concurrency model, and SQLite media assembly |
| [Demo Guide](examples/DEMO.md) · [Python Usage](examples/python/README.md) | Running the Windows x64 C++ GUI/headless demo and Python demo service |
| [Changelog](CHANGELOG.md) | Release history and version upgrades |

## License

Released under the [MIT License](LICENSE).
