"""Exercise the installed wheel with the same broker fixture as C++."""
import os
import time
from pathlib import Path

import sc411_mqtt_sdk as sdk


def make_config(root):
    config = sdk.Config()
    config.broker.host = "127.0.0.1"
    config.broker.port = int(os.environ["SC411_TEST_PORT"])
    config.broker.client_id = "sc411-python-smoke"
    if ca_file := os.environ.get("SC411_TEST_CA_FILE"):
        config.broker.ca_file = Path(ca_file)
    config.storage.root_dir = root
    config.storage.snapshot.retention_days = 1
    config.storage.snapshot.max_bytes = 1024 * 1024
    config.storage.record.retention_days = 1
    config.storage.record.max_bytes = 1024 * 1024
    config.storage.max_media_bytes = 2 * 1024 * 1024
    config.storage.assembly_timeout_ms = 3000
    first = sdk.DeviceConfig()
    first.serial_number = "SC411-SN-001"
    first.mac = "AA:BB:CC:DD:EE:01"
    first.id_source = sdk.DeviceIdSource.serial_number
    first.alarm_prefix = "/message"
    first.wake_prefix = "SC411SensingCam"
    second = sdk.DeviceConfig()
    second.mac = "AA:BB:CC:DD:EE:02"
    second.alarm_prefix = "/message-two"
    second.wake_prefix = first.wake_prefix
    config.devices = [first, second]
    return config


def wait(client, predicate, errors=None):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if predicate():
            return
        for event in client.poll_events(100):
            if event.kind == sdk.EventKind.error:
                if errors is None:
                    raise AssertionError(event.detail)
                errors.append(event.detail)
    assert predicate(), "Python SDK condition timed out"


def expect_error(action):
    """Assert that a public API call rejects an invalid request/configuration."""
    try:
        action()
    except (ValueError, RuntimeError):
        return
    raise AssertionError("expected the SDK call to reject invalid input")


def assert_invalid_configuration(root):
    invalid = make_config(root / "invalid-config")
    invalid.storage.max_media_bytes = 0
    client = sdk.Client(invalid)
    try:
        expect_error(client.start)
    finally:
        client.stop()

    bad = make_config(root / "invalid-upload-1")
    bad.http_upload.tls_cert_file = "only-cert.pem"
    expect_error(lambda: sdk.Client(bad))

    bad = make_config(root / "invalid-upload-2")
    bad.http_upload.advertise_scheme = "http"
    bad.http_upload.tls_cert_file = "cert.pem"
    bad.http_upload.tls_key_file = "key.pem"
    expect_error(lambda: sdk.Client(bad))

    bad = make_config(root / "invalid-upload-3")
    bad.http_upload.advertise_scheme = "https"
    bad.http_upload.advertise_host = ""
    expect_error(lambda: sdk.Client(bad))

    bad = make_config(root / "invalid-upload-4")
    bad.http_upload.advertise_host = "127.0.0.1/evil"
    expect_error(lambda: sdk.Client(bad))


def assert_tls_rejected(config):
    client = sdk.Client(config)
    connected = False
    errors = []
    try:
        try:
            client.start()
        except (ValueError, RuntimeError):
            return
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            connected = connected or client.connected()
            for event in client.poll_events(100):
                connected = connected or event.kind == sdk.EventKind.connected
                if event.kind in (sdk.EventKind.error, sdk.EventKind.disconnected):
                    errors.append(event.detail)
            if errors:
                break
        assert errors and not connected, f"TLS refusal was not observed: {errors}"
    finally:
        client.stop()


def assert_protocol_faults(client, errors):
    def received_marker():
        status = client.get_device_status("AABBCCDDEE02")
        return status is not None and "after_faults" in status.json and len(errors) >= 3

    wait(client, received_marker, errors)
    errors.extend(event.detail for event in client.poll_events() if event.kind == sdk.EventKind.error)
    assert len(errors) == 3, f"expected three protocol errors, got {errors!r}"
    lowered = "\n".join(errors).lower()
    for expected in ("identity", "json", "checksum"):
        assert expected in lowered, errors
    original = client.get_device_status("SC411-SN-001")
    assert "AA:BB:CC:DD:EE:01" in original.json and "wrong_device" not in original.json
    assert len(client.list_media()) == 5
    assert len(client.list_alarm_events("SC411-SN-001")) == 1
    assert len(client.list_alarm_events("AABBCCDDEE02")) == 1


def make_media_filter(device_id=None, kind=None, from_ms=None, until_ms=None, limit=100, offset=0):
    query = sdk.MediaFilter()
    if device_id is not None:
        query.device_id = device_id
    if kind is not None:
        query.kind = kind
    if from_ms is not None:
        query.from_ms = from_ms
    if until_ms is not None:
        query.until_ms = until_ms
    query.limit = limit
    query.offset = offset
    return query


def assert_burst(client):
    errors = []
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        for event in client.poll_events(100):
            if event.kind == sdk.EventKind.error:
                errors.append(event.detail)
        statuses = [client.get_device_status(device_id) for device_id in ("SC411-SN-001", "AABBCCDDEE02")]
        if all(status is not None and "after_burst" in status.json for status in statuses):
            if len(client.list_media()) == 64 and sum(len(client.list_alarm_events(device_id)) for device_id in ("SC411-SN-001", "AABBCCDDEE02")) == 64:
                break
    else:
        raise AssertionError("burst status/media/alarm barrier was not reached")
    assert errors == [], f"burst emitted unexpected SDK errors: {errors!r}"
    media = client.list_media()
    assert len({item.id for item in media}) == 64
    assert len(client.list_media(make_media_filter(device_id="SC411-SN-001"))) == 32
    assert len(client.list_media(make_media_filter(device_id="AABBCCDDEE02"))) == 32
    assert len(client.list_media(make_media_filter(kind=sdk.MediaKind.snapshot))) == 32
    assert len(client.list_media(make_media_filter(kind=sdk.MediaKind.record))) == 32
    for device_id in ("SC411-SN-001", "AABBCCDDEE02"):
        alarms = client.list_alarm_events(device_id)
        assert len(alarms) == 32
        assert len({alarm.event_id for alarm in alarms}) == 32
    for item in media[:4]:
        payload = (Path(os.environ["SC411_TEST_ROOT"]) / item.relative_path).read_bytes()
        assert payload
        signature = b"\xff\xd8" if item.kind == sdk.MediaKind.snapshot else b"ftyp"
        assert signature in payload[:32]


def main():
    root = Path(os.environ["SC411_TEST_ROOT"])
    config = make_config(root)
    scenario = os.environ.get("SC411_TEST_SCENARIO", "success")

    if scenario == "bad-ca":
        assert_tls_rejected(config)
        print("Python TLS bad-CA smoke passed")
        return
    if scenario == "bad-hostname":
        assert_tls_rejected(config)
        print("Python TLS bad-hostname smoke passed")
        return

    if scenario == "general":
        config.http_upload.mode = sdk.MediaPushMode.general
    elif scenario == "aws-s3":
        config.http_upload.mode = sdk.MediaPushMode.aws_s3
    elif scenario == "https-s3":
        config.http_upload.mode = sdk.MediaPushMode.aws_s3
        config.http_upload.advertise_scheme = "https"
        config.http_upload.advertise_host = "127.0.0.1"
        config.http_upload.tls_cert_file = Path(os.environ["SC411_TEST_UPLOAD_CERT"])
        config.http_upload.tls_key_file = Path(os.environ["SC411_TEST_UPLOAD_KEY"])

    assert_invalid_configuration(root)
    protocol_errors = [] if scenario in ("protocol", "dual-push") else None
    with sdk.Client(config) as client:
        if scenario == "general":
            assert client.http_upload_port() == 0
        else:
            assert client.http_upload_port() > 0
        wait(client, client.connected)
        devices = client.list_devices()
        assert [d.id for d in devices] == ["SC411-SN-001", "AABBCCDDEE02"]
        assert client.get_wake_request("missing-request") is None
        expired = client.wake("SC411-SN-001", "expired-request", int(time.time() * 1000) - 1)
        assert expired.state == sdk.WakeState.expired
        for device_id in (d.id for d in client.list_devices()):
            request = client.wake(device_id, device_id)
            assert request.state == sdk.WakeState.accepted
            wait(client, lambda: client.get_wake_request(device_id).state == sdk.WakeState.broker_acknowledged,
                 protocol_errors)
            duplicate = client.wake(device_id, device_id)
            assert duplicate.state == sdk.WakeState.broker_acknowledged
        expect_error(lambda: client.wake("AABBCCDDEE02", "SC411-SN-001"))
        if scenario in ("dual-push", "aws-s3", "https-s3"):
            expected_cam1 = 5 if scenario == "dual-push" else 2
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                for event in client.poll_events(100):
                    if event.kind == sdk.EventKind.error:
                        if protocol_errors is None:
                            raise AssertionError(event.detail)
                        protocol_errors.append(event.detail)
                if (len(client.list_media(make_media_filter(device_id="SC411-SN-001"))) == expected_cam1 and
                        len(client.list_media(make_media_filter(device_id="AABBCCDDEE02"))) == 1):
                    break
            else:
                raise AssertionError(f"{scenario} media did not complete in time")
            if scenario == "dual-push":
                assert any("curl res: 7" in err for err in protocol_errors), protocol_errors
            for item in client.list_media():
                assert (root / item.relative_path).is_file() and item.size_bytes > 0
            print(f"Python {scenario} smoke passed")
            return
        if scenario == "burst":
            assert_burst(client)
            client.stop()
            assert not client.connected()
            client.start()
            wait(client, client.connected)
            assert len(client.list_media()) == 64
            print("Python burst smoke passed")
            return
        wait(client, lambda: len(client.list_media()) == 5, protocol_errors)
        first_status = client.get_device_status("SC411-SN-001")
        assert first_status is not None
        assert client.list_alarm_events("SC411-SN-001")[0].event_id == "smoke-event-1"
        assert client.list_alarm_events("AABBCCDDEE02")[0].event_id == "smoke-event-2"
        media = client.list_media()
        assert len(client.list_media(make_media_filter(device_id="SC411-SN-001"))) == 3
        assert len(client.list_media(make_media_filter(kind=sdk.MediaKind.snapshot))) == 3
        assert len(client.list_media(make_media_filter(kind=sdk.MediaKind.record))) == 2
        page = make_media_filter(limit=1, offset=1)
        assert len(client.list_media(page)) == 1
        lower = min(item.received_at_ms for item in media)
        upper = max(item.received_at_ms for item in media)
        bounded = make_media_filter(from_ms=lower, until_ms=upper)
        assert len(client.list_media(bounded)) == len(media)
        empty = make_media_filter(from_ms=upper + 1)
        assert client.list_media(empty) == []
        assert client.get_media("missing-media") is None
        for item in media:
            assert client.get_media(item.id).relative_path == item.relative_path
            assert item.relative_path.parts[0] == item.device_id
            expected = b"ftypSC411-MP4-fragment" if item.kind == sdk.MediaKind.record else b"\xff\xd8SC411-SNAPSHOT\xff\xd9"
            assert (root / item.relative_path).read_bytes() == expected

        if scenario == "protocol":
            assert_protocol_faults(client, protocol_errors)

        # A second live client must not acquire the same storage root.
        locked = sdk.Client(config)
        try:
            expect_error(locked.start)
        finally:
            locked.stop()
        client.stop()
        assert not client.connected()
        expect_error(client.list_media)
        client.start()
        wait(client, client.connected)
        assert len(client.list_media()) == 5
    with sdk.Client(config) as reopened:
        assert len(reopened.list_media()) == 5
    print("Python wheel smoke passed")


if __name__ == "__main__":
    main()

