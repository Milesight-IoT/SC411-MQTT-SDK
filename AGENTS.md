# Repository Guidelines

## Project Structure

- `include/sc411_mqtt_sdk/` exposes the C++20 API. `src/` implements the client and media storage.
- `python/` implements the Python 3.10+ SDK, installed as `sc411_mqtt_sdk`.
- `examples/cpp/` and `examples/python/` contain the demos. Their shared REST contract is `examples/openapi.json`.
- `tests/` contains SDK and demo tests. `cmake/` contains build and packaging scripts. `docs/` contains the specification, design, and user manual, with images in `docs/assets/`.

## Build, Test, and Run Locally

Run from the repository root. For native builds, use an MSVC x64 developer shell with PowerShell, CMake, Ninja, and Strawberry Perl.

- Run `pwsh -File cmake/build_openssl.ps1`, then `pwsh -File cmake/build_mqtt_dependencies.ps1` to prepare native dependencies.
- `pwsh -File cmake/build_independent_sdk.ps1` builds and tests the C++ SDK and Python wheel.
- `pwsh -File cmake/build_demos.ps1` packages both demos and runs integration smoke tests.
- `python -m pip install -e .` installs the Python SDK for local development. For demo configuration and launch commands, see [the demo guide](examples/DEMO.md).

## Coding Style

Use four-space indentation in C++ and Python. Follow the existing `PascalCase` type names and `snake_case` function and field names. Keep MQTT protocol and storage behavior aligned across both SDKs. Update `examples/openapi.json` when the shared REST interface changes.

## Testing

Run `python -m unittest discover -s tests -p '*_test.py'` after installing the Python SDK. Name new unittest methods `test_<behavior>`. After a native build, run `ctest --test-dir build/independent/sdk --output-on-failure`. Use the isolated Mosquitto smoke tests for MQTT integration changes and cover both SDKs when changing shared behavior.

## Commits and Pull Requests

Use short, intent-focused subjects such as `docs(readme): explain where the SDK fits`. Add Lore trailers such as `Tested:` when they provide useful context. Open a draft PR with the reason for the change and the checks you ran. Link an issue when available and include screenshots for visible demo changes. Keep broker credentials and demo tokens in local `config.json` files.
