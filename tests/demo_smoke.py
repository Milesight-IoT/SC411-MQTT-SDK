#!/usr/bin/env python3
"""Exercise both SC411 Demo entry points against two discovered cameras."""
from __future__ import annotations

import argparse
import base64
import concurrent.futures
import json
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

from run_native_smoke import Mqtt, alarm_message, binary_chunk, put_file, vlq, wait_for_broker


CAMERAS = (
    ("AABBCCDDEE01", "AA:BB:CC:DD:EE:01", "SC411-SN-001", "cameras/one"),
    ("AABBCCDDEE02", "AA:BB:CC:DD:EE:02", "SC411-SN-002", "cameras/two"),
)
SNAPSHOT = b"\xff\xd8SC411-DEMO-SNAPSHOT\xff\xd9"
RECORD = b"ftypSC411-DEMO-MP4"
TOKEN = "test-only-bearer-token"


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def http_request(base: str, path: str, token: str | None = TOKEN,
                 body: dict | None = None, timeout: float = 2.0, method: str | None = None
                 ) -> tuple[int, bytes, dict[str, str]]:
    headers = {}
    payload = None
    if token is not None:
        headers["Authorization"] = f"Bearer {token}"
    if body is not None:
        payload = json.dumps(body).encode()
        headers["Content-Type"] = "application/json"
    request = urllib.request.Request(base + path, data=payload, headers=headers,
                                     method=method or ("POST" if body is not None else "GET"))
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            return response.status, response.read(), dict(response.headers.items())
    except urllib.error.HTTPError as error:
        return error.code, error.read(), dict(error.headers.items())


def json_request(base: str, path: str, token: str | None = TOKEN,
                 body: dict | None = None, timeout: float = 2.0,
                 method: str | None = None) -> tuple[int, object]:
    status, payload, _ = http_request(base, path, token, body, timeout, method)
    if not payload:
        return status, None
    return status, json.loads(payload)


def wait_until(predicate, message: str, timeout: float = 10.0):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            last = predicate()
            if last:
                return last
        except (OSError, urllib.error.URLError, json.JSONDecodeError):
            pass
        time.sleep(0.05)
    raise TimeoutError(f"{message}; last result: {last!r}")


def publish_camera_status(camera: Mqtt) -> None:
    for _, mac, serial, prefix in CAMERAS:
        camera.publish(prefix + "/status", json.dumps({
            "mac": mac, "sn": serial, "demo_smoke": True,
        }).encode())


def publish_camera_media_and_alarms(camera: Mqtt) -> None:
    for _, mac, serial, prefix in CAMERAS:
        camera.publish(prefix, alarm_message(mac, "demo-motion-" + serial))
        camera.publish(prefix + "/snapshot", json.dumps({
            "event_id": "demo-snapshot-" + serial,
            "mac_address": mac,
            "filename": "demo.jpg",
            "base64": base64.b64encode(SNAPSHOT).decode(),
        }).encode())
        camera.publish(prefix + "/record", binary_chunk(
            "demo-record-" + serial, "demo.mp4", RECORD, 0, len(RECORD) - 1))


def decode_json(message) -> tuple[str, object]:
    _, topic, payload = message
    return topic, json.loads(payload)


def publish_qos1(client: Mqtt, topic: str, payload: bytes) -> None:
    packet_id = client.packet_id
    client.packet_id += 1
    topic_bytes = topic.encode()
    body = struct.pack("!H", len(topic_bytes)) + topic_bytes
    body += struct.pack("!H", packet_id) + payload
    client.sock.sendall(bytes([0x32]) + vlq(len(body)) + body)


def receive_native_wake(camera: Mqtt, expected_mac: str) -> None:
    expected = "SC411SensingCam/wake/" + expected_mac
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        message = camera.receive(min(0.2, max(0.01, deadline - time.monotonic())))
        if not message or message[0] & 0xF0 != 0x30:
            continue
        _, topic, payload = message
        if not topic.startswith("SC411SensingCam/wake/"):
            continue
        assert topic == expected, f"expected native wake on {expected}, got {topic}"
        assert payload == b"wake", f"unexpected native wake payload: {payload!r}"
        return
    raise TimeoutError(f"no native wake published to {expected}")


def assert_no_native_wake(camera: Mqtt, duration: float = 0.35) -> None:
    deadline = time.monotonic() + duration
    while time.monotonic() < deadline:
        message = camera.receive(min(0.1, deadline - time.monotonic()))
        if message and message[0] & 0xF0 == 0x30:
            _, topic, _ = message
            assert not topic.startswith("SC411SensingCam/wake/"), \
                f"expired or duplicate request published a wake: {message!r}"


def wait_wake(base: str, request_id: str, expected_state: str) -> dict:
    def get_request():
        status, value = json_request(base, "/v1/wakes/" + urllib.parse.quote(request_id, safe=""))
        if status != 200 or not isinstance(value, dict):
            return None
        if value.get("state") == expected_state:
            return value
        return None
    return wait_until(get_request, f"wake {request_id} did not reach {expected_state}")


def wait_application_result(camera: Mqtt, app_topic: str, request_id: str,
                            expected_state: str) -> dict:
    expected_topic = app_topic + "/wake/result"
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        message = camera.receive(min(0.2, max(0.01, deadline - time.monotonic())))
        if not message or message[0] & 0xF0 != 0x30:
            continue
        _, topic, payload = message
        assert not topic.startswith("SC411SensingCam/wake/"), \
            f"expired app request published a native wake: {topic}"
        value = json.loads(payload)
        if topic == expected_topic and value.get("request_id") == request_id:
            if value.get("state") == expected_state:
                return value
    raise TimeoutError(f"no {expected_state} app MQTT result for {request_id}")


def wait_application_wake(camera: Mqtt, app_topic: str, request_id: str,
                          device_id: str) -> dict:
    expected_topic = app_topic + "/wake/result"
    native_topic = "SC411SensingCam/wake/" + device_id
    got_native_wake = False
    acknowledgement = None
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        message = camera.receive(min(0.2, max(0.01, deadline - time.monotonic())))
        if not message or message[0] & 0xF0 != 0x30:
            continue
        _, topic, payload = message
        if topic.startswith("SC411SensingCam/wake/"):
            assert topic == native_topic and payload == b"wake", \
                f"unexpected application wake route: {topic} {payload!r}"
            got_native_wake = True
        elif topic == expected_topic:
            value = json.loads(payload)
            if value.get("request_id") == request_id and value.get("state") == "broker_acknowledged":
                acknowledgement = value
                if got_native_wake:
                    return value
        if got_native_wake and acknowledgement:
            return acknowledgement
    raise TimeoutError(f"app MQTT wake flow did not finish for {request_id}")


def alarm_feed_path(**parameters: str | int) -> str:
    return "/v1/alarms?" + urllib.parse.urlencode(parameters)


def read_alarm_feed(base: str, **parameters: str | int) -> tuple[int, dict]:
    status, value = json_request(base, alarm_feed_path(**parameters))
    assert isinstance(value, dict), f"alarm feed returned a non-object response: {value!r}"
    return status, value


def assert_alarm_feed_contract(base: str, camera: Mqtt, app_topic: str) -> str:
    assert http_request(base, "/v1/alarms", token=None)[0] == 401

    # Each client starts from the same oldest retained event and owns its cursor.
    status, first_page = read_alarm_feed(base, limit=1)
    assert status == 200 and len(first_page["events"]) == 1, first_page
    first_alarm = first_page["events"][0]
    first_cursor = first_page["next_cursor"]
    assert first_alarm["event_id"] in {"demo-motion-" + item[2] for item in CAMERAS}
    assert re.fullmatch(r"[0-9a-f]{32}-[0-9]+", first_cursor), first_cursor

    status, independent_page = read_alarm_feed(base, limit=1)
    assert status == 200 and independent_page["events"] == [first_alarm], independent_page
    assert independent_page["next_cursor"] == first_cursor

    status, second_page = read_alarm_feed(base, cursor=first_cursor, limit=1)
    assert status == 200 and len(second_page["events"]) == 1, second_page
    second_alarm = second_page["events"][0]
    assert second_alarm["event_id"] != first_alarm["event_id"]
    second_cursor = second_page["next_cursor"]
    assert second_cursor != first_cursor

    # Advancing one caller does not consume events for another caller.
    status, end_of_feed = read_alarm_feed(base, cursor=second_cursor, limit=1)
    assert status == 200 and end_of_feed == {"events": [], "next_cursor": second_cursor}
    status, independent_second_page = read_alarm_feed(base, cursor=first_cursor, limit=1)
    assert status == 200 and independent_second_page["events"] == [second_alarm]

    # A device filter can advance over alarms for other cameras and return only matches.
    status, filtered = read_alarm_feed(
        base, cursor=first_cursor, device_id=second_alarm["device_id"], limit=10
    )
    assert status == 200 and filtered["events"] == [second_alarm], filtered
    status, before_filtered_alarm = read_alarm_feed(
        base, cursor=first_cursor, device_id=first_alarm["device_id"], limit=10
    )
    assert status == 200 and before_filtered_alarm["events"] == []
    assert before_filtered_alarm["next_cursor"] == first_cursor

    # Check malformed, future and expired cursor handling.
    status, malformed = read_alarm_feed(base, cursor="not-a-cursor")
    assert status == 400, malformed
    epoch, sequence = second_cursor.split("-", 1)
    future = f"{epoch}-{int(sequence) + 10000}"
    status, future_response = read_alarm_feed(base, cursor=future)
    assert status == 400, future_response
    status, expired = read_alarm_feed(base, cursor="00000000000000000000000000000000-0")
    assert status == 410, expired
    assert json_request(base, alarm_feed_path(limit=0))[0] == 400
    assert json_request(base, alarm_feed_path(limit=501))[0] == 400
    assert json_request(base, alarm_feed_path(wait_ms=20001))[0] == 400
    assert json_request(base, alarm_feed_path(wait_ms=-1))[0] == 400

    # A waiting reader returns early on an alarm while ordinary API calls and wake remain usable.
    poll_path = alarm_feed_path(cursor=second_cursor, device_id=CAMERAS[0][0],
                                limit=10, wait_ms=4000)
    started = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as executor:
        pending = executor.submit(json_request, base, poll_path, TOKEN, None, 5.0)
        time.sleep(0.2)

        normal_started = time.monotonic()
        status, devices = json_request(base, "/v1/devices", timeout=1.5)
        assert status == 200 and len(devices) == 2
        assert time.monotonic() - normal_started < 1.5, \
            "a pending long poll blocked ordinary API requests"

        request_id = "alarm-feed-wake-" + app_topic.replace("/", "-")
        wake_status, wake = json_request(
            base, f"/v1/devices/{CAMERAS[1][0]}/wake", body={"request_id": request_id}, timeout=1.5
        )
        assert wake_status in (200, 202) and wake["request_id"] == request_id
        receive_native_wake(camera, CAMERAS[1][0])
        wait_wake(base, request_id, "broker_acknowledged")

        media_status, media = json_request(base, "/v1/media")
        assert media_status == 200
        snapshot = next((item for item in media if item["kind"] == "snapshot"), None)
        assert snapshot is not None, media
        media_path = urllib.parse.quote(snapshot["id"], safe="")
        download_status, snapshot_bytes, _ = http_request(
            base, f"/v1/media/{media_path}/download"
        )
        assert download_status == 200 and snapshot_bytes == SNAPSHOT

        event_id = "alarm-feed-long-poll-" + app_topic.replace("/", "-")
        camera.publish(CAMERAS[0][3], alarm_message(CAMERAS[0][1], event_id))
        status, arrived = pending.result(timeout=5)

    assert status == 200 and len(arrived["events"]) == 1, arrived
    assert arrived["events"][0]["event_id"] == event_id
    assert arrived["events"][0]["device_id"] == CAMERAS[0][0]
    assert arrived["next_cursor"] != second_cursor
    assert time.monotonic() - started < 4, "alarm long poll did not return before its timeout"

    # If no matching alarm arrives, timeout keeps the caller's cursor unchanged.
    status, timeout_result = read_alarm_feed(
        base, cursor=arrived["next_cursor"], device_id=CAMERAS[1][0], limit=10, wait_ms=150
    )
    assert status == 200 and timeout_result == {
        "events": [], "next_cursor": arrived["next_cursor"]
    }, timeout_result

    # Up to eight waiters are admitted. The next one receives a prompt 429 response.
    saturated_path = alarm_feed_path(cursor=arrived["next_cursor"], device_id=CAMERAS[1][0],
                                     limit=10, wait_ms=4000)
    with concurrent.futures.ThreadPoolExecutor(max_workers=9) as executor:
        waiters = [executor.submit(json_request, base, saturated_path, TOKEN, None, 5.0)
                   for _ in range(8)]
        time.sleep(0.25)
        status, limited = json_request(base, saturated_path, timeout=1.0)
        assert status == 429, limited
        released_event = "alarm-feed-release-" + app_topic.replace("/", "-")
        camera.publish(CAMERAS[1][3], alarm_message(CAMERAS[1][1], released_event))
        for waiter in waiters:
            status, response = waiter.result(timeout=5)
            assert status == 200 and len(response["events"]) == 1, response
            assert response["events"][0]["event_id"] == released_event

    # Overflow the bounded replay window and verify an evicted cursor is rejected.
    device_id, mac, serial, topic = CAMERAS[0]
    suffix = app_topic.replace("/", "-")
    for index in range(1025):
        camera.publish(topic, alarm_message(mac, f"alarm-feed-eviction-{suffix}-{index:04d}"))
    barrier = "alarm-feed-eviction-barrier-" + suffix
    camera.publish(topic + "/status", json.dumps({
        "mac": mac, "sn": serial, "alarm_feed_barrier": barrier,
    }).encode())
    wait_until(lambda: barrier in json.dumps(
        json_request(base, f"/v1/devices/{device_id}/status")[1]
    ), "alarm replay eviction barrier was not processed")
    status, evicted = read_alarm_feed(base, cursor=first_cursor)
    assert status == 410, evicted

    # Return a cursor at the newest retained alarm so restart validation can
    # distinguish a new process epoch from an already-evicted cursor.
    status, page = read_alarm_feed(base, limit=500)
    assert status == 200 and page["events"], page
    latest_cursor = page["next_cursor"]
    while page["events"]:
        status, page = read_alarm_feed(base, cursor=latest_cursor, limit=500)
        assert status == 200, page
        if not page["events"]:
            break
        latest_cursor = page["next_cursor"]
    return latest_cursor


def assert_http_contract(base: str, root: Path, camera: Mqtt, app_topic: str) -> str:
    status, health = json_request(base, "/healthz", token=None)
    assert status == 200, f"health endpoint returned {status}"
    assert health["media_queue"] == {"pending": 0, "peak_pending": 0, "dropped": 0}
    assert http_request(base, "/v1/devices", token=None)[0] == 401

    status, devices = json_request(base, "/v1/devices")
    assert status == 200 and devices == [], \
        f"Demo did not start with an empty device registry: {devices!r}"
    _, first_mac, first_sn, first_root = CAMERAS[0]
    camera.publish(first_root + "/status", json.dumps({
        "mac": first_mac, "sn": first_sn,
    }).encode())
    alarm_first_id, second_mac, second_sn, second_root = CAMERAS[1]
    camera.publish(second_root, json.dumps({
        "mac_address": second_mac, "sn": second_sn,
        "event_id": "demo-motion-" + second_sn, "event_type": "Motion Detection",
    }).encode())

    def both_devices_discovered():
        status, found = json_request(base, "/v1/devices")
        if status != 200 or not isinstance(found, list):
            return None
        by_id = {item.get("id"): item for item in found}
        ids = {item[0] for item in CAMERAS}
        return by_id if ids.issubset(by_id) else None

    devices_by_id = wait_until(both_devices_discovered, "two cameras were not discovered")
    assert len(devices_by_id) == 2, f"unexpected discovered cameras: {devices_by_id!r}"
    assert json_request(base, f"/v1/devices/{alarm_first_id}/status")[0] == 404
    assert len(json_request(base, f"/v1/devices/{alarm_first_id}/alarms")[1]) == 1
    publish_camera_status(camera)
    for device_id, mac, serial, _ in CAMERAS:
        item = devices_by_id[device_id]
        assert item["mac"].upper().replace(":", "") == device_id
        assert item.get("serial_number") == serial
        def get_status():
            status, device_status = json_request(base, f"/v1/devices/{device_id}/status")
            return device_status if status == 200 else None

        device_status = wait_until(get_status, f"status did not arrive for {device_id}")
        assert device_status.get("device_id") == device_id

    # The second camera repeats its initial alarm as its media arrives.
    publish_camera_media_and_alarms(camera)
    for device_id, _, serial, _ in CAMERAS:
        status, alarms = json_request(base, f"/v1/devices/{device_id}/alarms")
        if status != 200 or len(alarms) != 1:
            wait_until(lambda: len(json_request(base, f"/v1/devices/{device_id}/alarms")[1]) == 1,
                       f"alarm did not map to {device_id}")
            status, alarms = json_request(base, f"/v1/devices/{device_id}/alarms")
        assert status == 200 and len(alarms) == 1, f"alarm did not map to {device_id}: {alarms!r}"
        assert alarms[0]["event_id"] == "demo-motion-" + serial

    # Repeat one valid event and confirm event ID deduplication.
    first_id, first_mac, first_serial, first_prefix = CAMERAS[0]
    camera.publish(first_prefix, alarm_message(first_mac, "demo-motion-" + first_serial))
    wait_until(lambda: len(json_request(base, f"/v1/devices/{first_id}/alarms")[1]) == 1,
               "duplicate SC411 alarm created an extra API event")

    wait_until(lambda: len(json_request(base, "/v1/media")[1]) == 4,
               "the four image and video files were not indexed")
    latest_alarm_cursor = assert_alarm_feed_contract(base, camera, app_topic)
    status, media = json_request(base, "/v1/media")
    assert status == 200 and len(media) == 4, f"expected four completed media items: {media!r}"
    assert len({item["device_id"] for item in media}) == 2
    initial_snapshots = [item for item in media if item["kind"] == "snapshot"]
    oldest_snapshot = min(initial_snapshots, key=lambda item: (item["received_at_ms"], item["id"]))
    for device_id, _, _, _ in CAMERAS:
        query = urllib.parse.urlencode({"device_id": device_id})
        status, per_device = json_request(base, "/v1/media?" + query)
        assert status == 200 and len(per_device) == 2
    expected_bytes = {
        "snapshot": SNAPSHOT,
        "record": RECORD,
    }
    for item in media:
        device_id = item["device_id"]
        assert device_id in {camera_info[0] for camera_info in CAMERAS}
        assert item["kind"] in expected_bytes
        path = urllib.parse.quote(item["id"], safe="")
        status, body, _ = http_request(base, f"/v1/media/{path}/download")
        assert status == 200 and body == expected_bytes[item["kind"]], \
            f"download bytes differ for media {item['id']}"
        local = root / Path(item["relative_path"])
        assert local.read_bytes() == expected_bytes[item["kind"]]

    # A topic that identified one camera cannot switch to another MAC later.
    first_id, first_mac, _, first_prefix = CAMERAS[0]
    second_id, second_mac, second_serial, second_prefix = CAMERAS[1]
    camera.publish(first_prefix + "/status", json.dumps({
        "mac": second_mac,
        "sn": "SC411-SN-CONFLICT",
        "demo_smoke": "identity_conflict",
    }).encode())
    camera.publish(second_prefix + "/status", json.dumps({
        "mac": second_mac, "sn": second_serial, "demo_smoke": "post_conflict",
    }).encode())
    wait_until(lambda: "post_conflict" in json.dumps(
        json_request(base, f"/v1/devices/{second_id}/status")[1]),
        "camera status stream did not advance past identity conflict")
    status, first_status = json_request(base, f"/v1/devices/{first_id}/status")
    assert status == 200 and "identity_conflict" not in json.dumps(first_status), \
        "conflicting SC411 identity overwrote first camera status"
    status, unchanged_devices = json_request(base, "/v1/devices")
    assert status == 200 and len(unchanged_devices) == 2
    status, second_status = json_request(base, f"/v1/devices/{second_id}/status")
    assert status == 200 and "identity_conflict" not in json.dumps(second_status)

    # Two identities on one alarm root make identity-less media ambiguous.
    shared_root = "cameras/shared"
    third_id, third_mac, third_serial = "CCDDEEFF0001", "CC:DD:EE:FF:00:01", "SC411-SN-SHARED-1"
    fourth_id, fourth_mac, fourth_serial = "CCDDEEFF0002", "CC:DD:EE:FF:00:02", "SC411-SN-SHARED-2"
    camera.publish(shared_root + "/status", json.dumps({
        "mac": third_mac, "sn": third_serial,
    }).encode())
    wait_until(lambda: len(json_request(base, "/v1/devices")[1]) == 3,
               "first shared-root camera was not discovered")
    camera.publish(shared_root + "/status", json.dumps({
        "mac": fourth_mac, "sn": fourth_serial,
    }).encode())
    camera.publish(shared_root + "/status", json.dumps({
        "mac": third_mac, "sn": third_serial, "demo_smoke": "after_root_collision",
    }).encode())
    wait_until(lambda: "after_root_collision" in json.dumps(
        json_request(base, f"/v1/devices/{third_id}/status")[1]),
        "shared-root identity collision was not processed")
    status, shared_devices = json_request(base, "/v1/devices")
    assert status == 200 and len(shared_devices) == 3
    assert fourth_id not in {device["id"] for device in shared_devices}
    camera.publish(shared_root + "/record", binary_chunk(
        "shared-no-identity", "shared.mp4", RECORD, 0, len(RECORD) - 1))
    time.sleep(0.25)
    status, after_shared_media = json_request(base, "/v1/media")
    assert status == 200 and len(after_shared_media) == 4, \
        "ambiguous identity-less media was stored for a shared camera root"

    # A third image exceeds the configured quota and removes the oldest image.
    quota_event = "demo-quota-" + first_id
    camera.publish(first_prefix + "/snapshot", json.dumps({
        "event_id": quota_event,
        "mac_address": first_mac,
        "filename": "quota.jpg",
        "base64": base64.b64encode(SNAPSHOT).decode(),
    }).encode())
    wait_until(lambda: any(item.get("event_id") == quota_event
                           for item in json_request(base, "/v1/media")[1]),
               "quota test image was not stored")
    status, quota_media = json_request(base, "/v1/media")
    assert status == 200 and len(quota_media) == 4
    remaining_snapshots = [item for item in quota_media if item["kind"] == "snapshot"]
    assert len(remaining_snapshots) == 2
    assert oldest_snapshot["id"] not in {item["id"] for item in quota_media}
    assert len([item for item in quota_media if item["kind"] == "record"]) == 2
    old_path = urllib.parse.quote(oldest_snapshot["id"], safe="")
    assert http_request(base, f"/v1/media/{old_path}/download")[0] == 404
    assert not (root / Path(oldest_snapshot["relative_path"])).exists()

    for invalid_id in (123, ""):
        status, error = json_request(base, f"/v1/devices/{first_id}/wake",
                                     body={"request_id": invalid_id})
        assert status == 400, error

    # An expired request is recorded without publishing to the SC411 wake topic.
    expired_id = "demo-expired-" + app_topic.replace("/", "-")
    status, expired = json_request(base, f"/v1/devices/{first_id}/wake", body={
        "request_id": expired_id,
        "expires_at_ms": int(time.time() * 1000) - 1000,
    })
    assert status == 410 and expired.get("state") == "expired", expired
    assert_no_native_wake(camera)

    status, missing_device = json_request(base, "/v1/devices/FFFFFFFFFFFF/status")
    assert status == 404, f"unknown device returned {status}: {missing_device!r}"

    # Verify HTTP pagination bounds, short-path non-underflow, and '+' preservation in paths.
    assert json_request(base, "/v1/media?limit=999999999999999999999")[0] == 400
    assert json_request(base, "/v1/devices/wake", body={"request_id": "bad"})[0] == 404
    assert http_request(base, "/v1/media/download")[0] == 404
    plus_id = "wake+plus-" + app_topic.replace("/", "-")
    plus_status, plus_wake = json_request(
        base, f"/v1/devices/{first_id}/wake", body={"request_id": plus_id}
    )
    assert plus_status in (200, 202) and plus_wake["request_id"] == plus_id, plus_wake
    receive_native_wake(camera, first_id)
    wait_wake(base, plus_id, "broker_acknowledged")
    assert json_request(base, f"/v1/wakes/{urllib.parse.quote(plus_id, safe='')}")[0] == 200
    assert json_request(base, f"/v1/wakes/{plus_id}")[0] == 200

    # HTTP wake, its duplicate, and an ID collision must publish at most once.
    request_id = "demo-http-wake-" + app_topic.replace("/", "-")
    status, wake = json_request(base, f"/v1/devices/{first_id}/wake", body={"request_id": request_id})
    assert status in (200, 202) and wake.get("request_id") == request_id, wake
    receive_native_wake(camera, first_id)
    acknowledged = wait_wake(base, request_id, "broker_acknowledged")
    status, duplicate = json_request(base, f"/v1/devices/{first_id}/wake", body={"request_id": request_id})
    assert status in (200, 202) and duplicate.get("state") == "broker_acknowledged", duplicate
    collision_status, _ = json_request(base, f"/v1/devices/{CAMERAS[1][0]}/wake",
                                       body={"request_id": request_id})
    assert collision_status == 409, f"cross-device request ID collision returned {collision_status}"
    assert_no_native_wake(camera)

    # Reusing the HTTP request ID through the application MQTT entry is idempotent.
    publish_qos1(camera, app_topic + "/wake/request", json.dumps({
        "device_id": first_id, "request_id": request_id,
    }).encode())
    replay_result = wait_application_result(camera, app_topic, request_id, "broker_acknowledged")
    assert replay_result["device_id"] == first_id
    assert_no_native_wake(camera)

    # Application MQTT commands use the same device ID and native wake route.
    app_request_id = "demo-app-wake-" + app_topic.replace("/", "-")
    publish_qos1(camera, app_topic + "/wake/request", json.dumps({
        "device_id": CAMERAS[1][0], "request_id": app_request_id,
    }).encode())
    result = wait_application_wake(camera, app_topic, app_request_id, CAMERAS[1][0])
    assert result["device_id"] == CAMERAS[1][0]
    assert result["request_id"] == app_request_id
    assert acknowledged["state"] == "broker_acknowledged"

    expired_app_id = "demo-app-expired-" + app_topic.replace("/", "-")
    publish_qos1(camera, app_topic + "/wake/request", json.dumps({
        "device_id": first_id,
        "request_id": expired_app_id,
        "expires_at_ms": int(time.time() * 1000) - 1000,
    }).encode())
    expired_result = wait_application_result(camera, app_topic, expired_app_id, "expired")
    assert expired_result["device_id"] == first_id
    assert_no_native_wake(camera)
    return latest_alarm_cursor


def run_demo(name: str, command: list[str], temp: Path, broker_port: int,
             camera: Mqtt, env: dict[str, str]) -> None:
    root = temp / (name + "-media")
    app_topic = "demo/" + name
    config = {
        "broker": {
            "host": "127.0.0.1",
            "port": broker_port,
            "client_id": "sc411-" + name,
            "username": "",
            "password": "",
            "ca_file": "",
        },
        "discovery_topic": "cameras/#",
        "wake_prefix": "SC411SensingCam",
        "storage": {
            "root_dir": str(root),
            "snapshot": {"retention_days": 1, "max_bytes": 2 * len(SNAPSHOT)},
            "record": {"retention_days": 1, "max_bytes": 1024 * 1024},
            "max_media_bytes": 2 * 1024 * 1024,
            "assembly_timeout_ms": 3000,
            "min_free_bytes": 0,
        },
        "http": {"port": free_port(), "token": TOKEN},
        "app_topic": app_topic,
    }
    config_path = temp / (name + "-config.json")
    config_path.write_text(json.dumps(config), encoding="utf-8")
    camera.subscribe(app_topic + "/wake/result")
    log_path = temp / (name + ".log")
    base = f"http://127.0.0.1:{config['http']['port']}"
    log_path.write_bytes(b"")
    creationflags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0

    def launch(output):
        return subprocess.Popen(
            command + ["--config", str(config_path), "--headless"],
            stdout=output, stderr=subprocess.STDOUT, env=env, creationflags=creationflags,
        )

    def wait_until_ready():
        wait_until(lambda: json_request(base, "/healthz", token=None)[1].get("connected"),
                   f"{name} MQTT and HTTP service did not become ready", timeout=15)

    def stop_gracefully(child):
        if child.poll() is not None:
            return
        if os.name == "nt":
            child.send_signal(signal.CTRL_BREAK_EVENT)
        else:
            child.terminate()
        try:
            child.wait(timeout=5)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait()
            raise AssertionError(f"{name} Demo did not stop with an active alarm poll")

    with log_path.open("ab") as output:
        child = launch(output)
        try:
            wait_until_ready()
            restart_cursor = assert_http_contract(base, root, camera, app_topic)
            quota_path = "/v1/storage/quotas"
            initial_quotas = {kind: config["storage"][kind] for kind in ("snapshot", "record")}
            assert json_request(base, quota_path) == (200, initial_quotas)
            assert json_request(base, quota_path, token=None)[0] == 401
            new_quotas = {**initial_quotas, "snapshot": {"retention_days": 2, "max_bytes": len(SNAPSHOT)}}
            assert json_request(base, quota_path, token=None, body=new_quotas, method="PUT")[0] == 401
            for invalid in ({"snapshot": new_quotas["snapshot"]},
                            {**new_quotas, "record": {"retention_days": 1, "max_bytes": 0}},
                            {**new_quotas, "snapshot": {"retention_days": True, "max_bytes": 20}}):
                assert json_request(base, quota_path, body=invalid, method="PUT")[0] == 400
            assert json_request(base, quota_path) == (200, initial_quotas)
            _, snapshots = json_request(base, "/v1/media?kind=snapshot")
            assert len(snapshots) == 2
            assert json_request(base, quota_path, body=new_quotas, method="PUT") == (200, new_quotas)
            assert json_request(base, quota_path) == (200, new_quotas)
            wait_until(lambda: len(json_request(base, "/v1/media?kind=snapshot")[1]) == 1,
                       f"{name} did not apply the new snapshot quota")
            assert len(json_request(base, "/v1/media?kind=record")[1]) == 2
            assert len(list(root.glob("**/snapshot/*.jpg"))) == 1
            assert json.loads(config_path.read_text(encoding="utf-8"))["storage"] == config["storage"]
            print(f"{name} discovery/API/MQTT and alarm long-poll smoke passed")

            # Stop with a known-pending poll, then verify it is released promptly.
            poll_path = alarm_feed_path(
                cursor=restart_cursor, device_id=CAMERAS[1][0], limit=10, wait_ms=20000
            )
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as executor:
                pending = executor.submit(json_request, base, poll_path, TOKEN, None, 25.0)
                time.sleep(0.25)
                assert not pending.done(), "shutdown poll was not left waiting"
                stop_gracefully(child)
                try:
                    status, response = pending.result(timeout=3)
                except (urllib.error.URLError, ConnectionError, OSError):
                    pass
                else:
                    assert status in (200, 503), response
                    if status == 200:
                        assert response == {"events": [], "next_cursor": restart_cursor}, response

            # The feed epoch belongs to this Demo run; old cursors must not revive.
            child = launch(output)
            wait_until_ready()
            assert json_request(base, quota_path) == (200, initial_quotas)
            status, stale_cursor = read_alarm_feed(base, cursor=restart_cursor)
            assert status == 410, stale_cursor
            status, fresh_feed = read_alarm_feed(base)
            assert status == 200 and fresh_feed["events"] == [], fresh_feed
            old_epoch = restart_cursor.split("-", 1)[0]
            new_epoch = fresh_feed["next_cursor"].split("-", 1)[0]
            assert new_epoch != old_epoch, (restart_cursor, fresh_feed)
            print(f"{name} alarm long-poll, restart-cursor, and pending-poll shutdown smoke passed")
        except Exception as error:
            if child.poll() is None:
                child.kill()
                child.wait()
            output.flush()
            details = log_path.read_text(encoding="utf-8", errors="replace")
            raise RuntimeError(f"{name} demo failed: {error}\n{details}") from error
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()


def run_demo_dual_push(name: str, command: list[str], temp: Path, broker_port: int,
                       camera: Mqtt, env: dict[str, str]) -> None:
    root = temp / (name + "-dual-media")
    app_topic = "demo/" + name + "-dual"
    config = {
        "broker": {
            "host": "127.0.0.1",
            "port": broker_port,
            "client_id": "sc411-" + name + "-dual",
            "username": "",
            "password": "",
            "ca_file": "",
        },
        "discovery_topic": "cameras/#",
        "wake_prefix": "SC411SensingCam",
        "storage": {
            "root_dir": str(root),
            "snapshot": {"retention_days": 1, "max_bytes": 1024 * 1024},
            "record": {"retention_days": 1, "max_bytes": 1024 * 1024},
            "max_media_bytes": 2 * 1024 * 1024,
            "assembly_timeout_ms": 3000,
            "min_free_bytes": 0,
        },
        "http_upload": {
            "enabled": True,
            "mode": "adaptive",
            "bind_host": "127.0.0.1",
            "port": 0,
            "advertise_host": "127.0.0.1",
            "request_ttl_ms": 300000,
            "cgi_timeout_ms": 2500,
        },
        "http": {"port": free_port(), "token": TOKEN},
        "app_topic": app_topic,
    }
    config_path = temp / (name + "-dual-config.json")
    config_path.write_text(json.dumps(config), encoding="utf-8")
    log_path = temp / (name + "-dual.log")
    base = f"http://127.0.0.1:{config['http']['port']}"
    log_path.write_bytes(b"")
    creationflags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    with log_path.open("ab") as output:
        child = subprocess.Popen(
            command + ["--config", str(config_path), "--headless"],
            stdout=output, stderr=subprocess.STDOUT, env=env, creationflags=creationflags,
        )
        try:
            wait_until(lambda: json_request(base, "/healthz", token=None)[1].get("connected"),
                       f"{name} dual-push demo did not become ready", timeout=15)
            _, mac, serial, prefix = CAMERAS[0]
            camera.publish(prefix + "/status", json.dumps({
                "mac": mac, "sn": serial, "wifiSta": {"connectItem": {"ipAddress": "127.0.0.1", "connected": 2}},
            }).encode())
            wait_until(lambda: len(json_request(base, "/v1/devices")[1]) == 1,
                       f"{name} dual-push camera not discovered")

            mode_by_event = {53: 1, 55: 0}

            def pump_cgi_and_wait_upload(expected_event_id: str | None = None,
                                         expect_upload: bool = True, timeout: float = 8.0) -> dict | None:
                deadline = time.monotonic() + timeout
                while time.monotonic() < deadline:
                    msg = camera.receive(0.1)
                    if msg and msg[0] & 0xF0 == 0x30:
                        _, topic, payload = msg
                        if topic == prefix + "/api/v1/uplink":
                            req = json.loads(payload)
                            ev_num = int(req["data"]["eventType"])
                            camera.publish(prefix + "/api/v1/downlink", json.dumps({
                                "msgId": req["msgId"],
                                "mac": mac,
                                "status": 200,
                                "format": "json",
                                "data": {
                                    "eventType": ev_num,
                                    "pushAction": {"enable": 1, "filePushMethod": mode_by_event.get(ev_num, 0)},
                                },
                            }).encode())
                        elif topic == prefix + "/message":
                            cmd = json.loads(payload)
                            if not expect_upload:
                                raise AssertionError(f"unexpected alarmUpload in General mode: {cmd}")
                            if expected_event_id is None or cmd.get("event_id") == expected_event_id:
                                return cmd
                    if not expect_upload and time.monotonic() + 0.5 > deadline:
                        return None
                if expect_upload:
                    raise TimeoutError(f"{name} did not emit alarmUpload for {expected_event_id}")
                return None

            # 1. Scheduled Task in General mode (filePushMethod=0)
            camera.publish(prefix, json.dumps({
                "event_id": "demo-dual-general",
                "event_type": "Scheduled Task",
                "mac_address": mac,
                "video_clip": {"index": 0, "filename": "dual_general.mp4"},
            }).encode())
            pump_cgi_and_wait_upload(expect_upload=False, timeout=1.2)
            camera.publish(prefix + "/record", binary_chunk(
                "demo-dual-general", "dual_general.mp4", RECORD, 0, len(RECORD) - 1))
            wait_until(lambda: len(json_request(base, "/v1/media")[1]) == 1,
                       f"{name} dual-push General record was not stored")

            # 2. Motion Detection in AWS S3 mode (filePushMethod=1)
            camera.publish(prefix, json.dumps({
                "event_id": "demo-dual-s3",
                "event_type": "Motion Detection",
                "mac_address": mac,
                "snapshot": [{"index": 0, "filename": "dual_s3.jpg"}],
                "video_clip": {"index": 0, "filename": "dual_s3.mp4"},
            }).encode())
            cmd = pump_cgi_and_wait_upload(expected_event_id="demo-dual-s3")
            snap_url = cmd["snapshot"][0]["filename"]
            vid_url = cmd["video_clip"]["filename"]
            assert put_file(snap_url, SNAPSHOT, expect_continue=True) == 200
            assert put_file(vid_url, RECORD, expect_continue=True) == 200
            camera.publish(prefix + "/result", json.dumps({
                "type": "alarmUploadResult",
                "event_id": "demo-dual-s3",
                "mac_address": mac,
                "snapshot": [{"index": 0, "method": "PUT", "filename": snap_url, "result": "success"}],
                "video_clip": {"index": 0, "method": "PUT", "filename": vid_url, "result": "success"},
            }).encode())
            wait_until(lambda: len(json_request(base, "/v1/media")[1]) == 3,
                       f"{name} dual-push S3 media were not stored")

            # 3. Online switch Scheduled Task (55) -> S3 (1)
            mode_by_event[55] = 1
            camera.publish(prefix, json.dumps({
                "event_id": "demo-dual-switch",
                "event_type": "Scheduled Task",
                "mac_address": mac,
                "snapshot": [{"index": 0, "filename": "dual_switch.jpg"}],
            }).encode())
            cmd2 = pump_cgi_and_wait_upload(expected_event_id="demo-dual-switch")
            assert put_file(cmd2["snapshot"][0]["filename"], SNAPSHOT) == 200
            wait_until(lambda: len(json_request(base, "/v1/media")[1]) == 4,
                       f"{name} online S3 switch image was not stored")

            _, media = json_request(base, "/v1/media")
            for item in media:
                path = urllib.parse.quote(item["id"], safe="")
                status, body, _ = http_request(base, f"/v1/media/{path}/download")
                expected = SNAPSHOT if item["kind"] == "snapshot" else RECORD
                assert status == 200 and body == expected, (item, status, len(body))
            print(f"{name} dual-push (General + AWS S3) smoke passed")
        except Exception as error:
            if child.poll() is None:
                child.kill()
                child.wait()
            output.flush()
            details = log_path.read_text(encoding="utf-8", errors="replace")
            raise RuntimeError(f"{name} dual-push demo failed: {error}\n{details}") from error
        finally:
            if child.poll() is None:
                if os.name == "nt":
                    child.send_signal(signal.CTRL_BREAK_EVENT)
                else:
                    child.terminate()
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cpp-demo", type=Path)
    parser.add_argument("--python-module", type=Path)
    parser.add_argument("--python", default=sys.executable)
    parser.add_argument("--mosquitto", default=os.environ.get("MOSQUITTO_BIN", "mosquitto"))
    parser.add_argument("--only", choices=("cpp", "python"))
    args = parser.parse_args()
    if args.only == "cpp" and not args.cpp_demo:
        parser.error("--only cpp requires --cpp-demo")
    if args.only == "python" and not args.python_module:
        parser.error("--only python requires --python-module")
    if args.only is None and (not args.cpp_demo or not args.python_module):
        parser.error("provide both --cpp-demo and --python-module, or use --only")

    port = free_port()
    with tempfile.TemporaryDirectory(prefix="sc411-demo-smoke-") as directory:
        temp = Path(directory)
        conf = temp / "mosquitto.conf"
        acl = temp / "aclfile"
        acl.write_text(
            "topic readwrite cameras/#\n"
            "topic readwrite SC411SensingCam/wake/+\n"
            "topic readwrite demo/+/wake/request\n"
            "topic readwrite demo/+/wake/result\n", encoding="utf-8")
        conf.write_text(
            f"listener {port} 127.0.0.1\nallow_anonymous true\n"
            f"acl_file {acl.as_posix()}\n"
            "connection_messages false\nlog_type all\n", encoding="utf-8")
        broker_log = temp / "broker.log"
        with broker_log.open("wb") as output:
            broker = subprocess.Popen([args.mosquitto, "-c", str(conf)],
                                      stdout=output, stderr=subprocess.STDOUT)
        camera = None
        try:
            wait_for_broker(broker, port, broker_log)
            camera = Mqtt("127.0.0.1", port, "sc411-demo-test-devices")
            camera.subscribe("SC411SensingCam/wake/+")
            selected = []
            env = dict(os.environ)
            if args.only in (None, "cpp"):
                if not args.cpp_demo.is_file():
                    raise FileNotFoundError(args.cpp_demo)
                selected.append(("cpp", [str(args.cpp_demo)], dict(env)))
            if args.only in (None, "python"):
                if not args.python_module.exists():
                    raise FileNotFoundError(args.python_module)
                env_command = [args.python, "-m", "sc411_demo"]
                module_root = str(args.python_module.parent.parent)
                env["PYTHONPATH"] = module_root + os.pathsep + env.get("PYTHONPATH", "")
                selected.append(("python", env_command, dict(env)))
            for name, command, demo_env in selected:
                run_demo(name, command, temp, port, camera, demo_env)
            traffic = broker_log.read_text(encoding="utf-8", errors="replace")
            assert "/api/v1/" not in traffic, "Demo subscribed or published CGI conversion topics"
            camera.subscribe("cameras/+/api/v1/uplink")
            camera.subscribe("cameras/+/message")
            for name, command, demo_env in selected:
                run_demo_dual_push(name, command, temp, port, camera, demo_env)
            traffic = broker_log.read_text(encoding="utf-8", errors="replace")
            assert "denied" not in traffic.lower(), f"MQTT ACL denied a required topic: {traffic}"
            print("SC411 Demo smoke passed")
            return 0
        finally:
            if camera:
                camera.close()
            broker.terminate()
            broker.wait(timeout=3)


if __name__ == "__main__":
    raise SystemExit(main())
