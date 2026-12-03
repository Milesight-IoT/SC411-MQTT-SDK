# Changelog

All notable user-facing changes to **SC411-MQTT-SDK** are documented in this file.
The format is based on [Keep a Changelog 1.1.0](https://keepachangelog.com/en/1.1.0/).

## [0.2.0] - 2026-12-03

First public GitHub release. Current component versions are C++ SDK `0.2.0`,
Python SDK `0.2.0`, and Demo OpenAPI `1.3.0`.

### Added

- Standalone C++ and pure-Python SDKs, plus a Windows x64 GUI/headless Demo and a Python CLI Demo. Both discover SC411 cameras from native MQTT status/alarm messages, support wake requests, and store snapshots and recordings locally.
- Local loopback HTTP API and application MQTT wake interface across both Demos, including cursor-based incremental alarm reading and long polling (`GET /v1/alarms`), as well as media filtering and downloads.
- Local media archiving under `<root>/<device_id>/<YYYY>/<MM>/<DD>/<HH>/<kind>/<id>.<ext>` using UTC receipt time and SQLite indexing.
- **Storage quota API.** Both Demos support `GET /v1/storage/quotas` to inspect active limits and `PUT /v1/storage/quotas` to update `snapshot` and `record` quotas (`retention_days` and `max_bytes`). Changes take effect immediately for the running instance; restarting reloads `config.json`.
- **Async queue telemetry.** `GET /healthz` reports `media_queue.pending`, `peak_pending`, and `dropped` for SDK-side write queue monitoring.
- MIT `LICENSE`, `.gitattributes`, English [Specification](docs/Specification.md) (rated **64ch cameras / 300 msg/s**), [User Manual](docs/User-Manual.md), [Detailed Design](docs/Detailed-Design.md), and [OpenAPI specification](examples/openapi.json).

### Changed

- Standardized repository, CMake project/targets (`SC411MQTTSDK::sc411_mqtt_sdk`), Python distribution and import names (`sc411-mqtt-sdk` / `sc411_mqtt_sdk`), and Demo archive names under `SC411-MQTT-SDK`.
- **Asynchronous media writer.** Decoupled MQTT message receipt from disk I/O via a single background writer thread per SDK instance with bounded buffering (4,096 chunks or 256 MiB payload, whichever is reached first) and graceful drain on `stop()`.
- Both C++ and Python now compare overlapping retransmitted media chunks in 64 KiB blocks and coalesce adjacent/overlapping byte ranges in SQLite.
- Serialized all runtime `libmosquitto` publish and disconnect calls onto the C++ SDK `worker` thread to avoid races when Mosquitto is built with `WITH_THREADING=OFF`.

### Fixed

- Enforced strict media file extension allowlists on disk (`.jpg`/`.jpeg`/`.png` for snapshots; `.mp4`/`.mkv`/`.avi`/`.ts`/`.mov` for recordings) and secondary path/extension validation before opening files in the Windows GUI.
- Added SQLite path containment checks in C++ storage, case-insensitive MD5 verification, `EVP_MD_CTX` cleanup on error, pre-insert `min_free_bytes` checks, and caps on concurrent incomplete assemblies (256), discovered devices (512), in-memory alarms/wakes (4,096), and long-poll waiters (8).
- Hardened the C++ HTTP server with constant-time Bearer token comparison, `+`-preserving path decoding, underflow-safe route matching, socket send/receive timeouts, and pagination bounds; aligned Python `/v1/media` pagination bounds and socket timeouts.
- Fixed `--headless` C++ Demo startup failures to write to `stderr` and exit with code `1` instead of blocking on a GUI dialog; added automatic Visual Studio discovery via `vswhere.exe` in PowerShell build scripts.
