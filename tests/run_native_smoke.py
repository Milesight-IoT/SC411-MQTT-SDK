#!/usr/bin/env python3
"""Run the public C++ caller against an isolated local mosquitto broker."""
from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import socket
import ssl
import struct
import subprocess
import tempfile
import time
from pathlib import Path


def vlq(value: int) -> bytes:
    out = bytearray()
    while True:
        digit = value % 128
        value //= 128
        out.append(digit | (128 if value else 0))
        if not value:
            return bytes(out)


class Mqtt:
    def __init__(self, host: str, port: int, client_id: str, ca: Path | None = None):
        self.sock = socket.create_connection((host, port), timeout=3)
        if ca:
            context = ssl.create_default_context(cafile=ca)
            self.sock = context.wrap_socket(self.sock, server_hostname=host)
        self.sock.settimeout(0.2)
        payload = struct.pack("!H", 4) + b"MQTT" + bytes([4, 2]) + struct.pack("!H", 10)
        payload += struct.pack("!H", len(client_id)) + client_id.encode()
        self.sock.sendall(bytes([0x10]) + vlq(len(payload)) + payload)
        if self._packet() != (0x20, b"\x00\x00"):
            raise RuntimeError("broker rejected CONNECT")
        self.packet_id = 1

    def _packet(self):
        first = self.sock.recv(1)
        if not first:
            raise EOFError("broker closed connection")
        multiplier = 1
        length = 0
        while True:
            digit = self.sock.recv(1)[0]
            length += (digit & 127) * multiplier
            if digit & 128 == 0:
                break
            multiplier *= 128
        data = b""
        while len(data) < length:
            chunk = self.sock.recv(length - len(data))
            if not chunk:
                raise EOFError("broker closed connection during a packet")
            data += chunk
        return first[0], data

    def subscribe(self, topic: str):
        packet_id = self.packet_id
        self.packet_id += 1
        payload = struct.pack("!H", packet_id) + struct.pack("!H", len(topic)) + topic.encode() + b"\0"
        self.sock.sendall(bytes([0x82]) + vlq(len(payload)) + payload)
        while True:
            kind, data = self._packet()
            if kind == 0x90 and struct.unpack("!H", data[:2])[0] == packet_id:
                return

    def publish(self, topic: str, payload: bytes):
        body = struct.pack("!H", len(topic)) + topic.encode() + payload
        self.sock.sendall(bytes([0x30]) + vlq(len(body)) + body)

    def receive(self, timeout: float = 0.2):
        self.sock.settimeout(timeout)
        try:
            kind, data = self._packet()
        except socket.timeout:
            return None
        if kind & 0xF0 != 0x30:
            return kind, b"", data
        length = struct.unpack("!H", data[:2])[0]
        return kind, data[2:2 + length].decode(), data[2 + length:]

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def binary_chunk(event: str, filename: str, data: bytes, start: int, end: int) -> bytes:
    header = json.dumps({"Content-Type": "application/octet-stream", "X-Event-ID": event,
                         "X-File-Name": filename, "X-File-MD5": hashlib.md5(data).hexdigest(),
                         "Content-Range": f"{start}-{end}/{len(data)}"}, separators=(",", ":")).encode()
    head = struct.pack("!I", len(header) + 1) + header + b"\0"
    return head + data[start:end + 1]


def certificate(openssl: Path, work: Path, name: str, host: str) -> tuple[Path, Path]:
    cert, key = work / f"{name}.pem", work / f"{name}-key.pem"
    config = work / "request.cnf"
    config.write_text("[req]\ndistinguished_name=dn\n[dn]\n", encoding="utf-8")
    subprocess.run(
        [str(openssl), "req", "-x509", "-newkey", "rsa:2048", "-noenc",
         "-config", str(config), "-subj", f"/CN={host}",
         "-addext", f"subjectAltName=IP:{host}", "-days", "1",
         "-keyout", str(key), "-out", str(cert)],
        check=True, capture_output=True,
    )
    return cert, key


CAMERAS = {
    "AABBCCDDEE01": ("/message", "AA:BB:CC:DD:EE:01", "SC411-SN-001", 1),
    "AABBCCDDEE02": ("/message-two", "AA:BB:CC:DD:EE:02", "", 2),
}
SNAPSHOT = b"\xff\xd8SC411-SNAPSHOT\xff\xd9"
RECORD = b"ftypSC411-MP4-fragment"
BURST_FILES_PER_DEVICE = 32


def send_status(device: Mqtt, mac_key: str, **fields) -> None:
    prefix, mac, serial, _ = CAMERAS[mac_key]
    payload = {"mac": mac, "sn": serial, "wifiSta": {"connectItem": {"ipAddress": "127.0.0.1", "connected": 2}}, **fields}
    device.publish(prefix + "/status", json.dumps(payload).encode())


def alarm_message(mac: str, event: str) -> bytes:
    return json.dumps({"event_id": event, "event_type": "Motion Detection", "mac_address": mac}).encode()


def photo_message(mac: str, event: str) -> bytes:
    return json.dumps({"event_id": event, "mac_address": mac, "filename": "base64.jpg",
                       "base64": base64.b64encode(SNAPSHOT).decode()}).encode()


def put_file(url: str, body: bytes, expect_continue: bool = False,
             content_length_override: int | None = None, ca: Path | None = None) -> int:
    import urllib.parse
    parsed = urllib.parse.urlsplit(url)
    host = parsed.hostname or "127.0.0.1"
    port = parsed.port or (443 if parsed.scheme == "https" else 80)
    path = parsed.path
    declared_len = len(body) if content_length_override is None else content_length_override
    sock = socket.create_connection((host, port), timeout=5)
    if parsed.scheme == "https":
        if ca is None:
            raise AssertionError("HTTPS upload test requires CA path")
        context = ssl.create_default_context(cafile=ca)
        sock = context.wrap_socket(sock, server_hostname=host)
    with sock:
        sock.settimeout(5.0)
        headers = f"PUT {path} HTTP/1.1\r\nHost: {host}:{port}\r\nContent-Length: {declared_len}\r\n"
        if expect_continue:
            headers += "Expect: 100-continue\r\n"
        headers += "Connection: close\r\n\r\n"
        sock.sendall(headers.encode("ascii"))
        if expect_continue:
            interim = sock.recv(1024)
            if interim.startswith(b"HTTP/1.1 100"):
                sock.sendall(body)
            else:
                line = interim.split(b"\r\n", 1)[0]
                return int(line.split()[1])
        else:
            sock.sendall(body)
        resp = b""
        while True:
            chunk = sock.recv(1024)
            if not chunk:
                break
            resp += chunk
        first_line = resp.split(b"\r\n", 1)[0]
        return int(first_line.split()[1])


def send_camera_data(device: Mqtt, mac_key: str, scenario: str) -> None:
    prefix, mac, _, sequence = CAMERAS[mac_key]
    send_status(device, mac_key)
    if scenario in ("dual-push", "aws-s3", "https-s3"):
        if mac_key == "AABBCCDDEE02":
            device.publish(prefix, alarm_message(mac, "dp-cam2-general"))
            device.publish(prefix + "/record", binary_chunk("dp-cam2-general", "cam2.mp4", RECORD, 0, len(RECORD) - 1))
        return
    if scenario == "burst":
        for index in range(BURST_FILES_PER_DEVICE):
            event = f"burst-{index}"
            device.publish(prefix, alarm_message(mac, event))
            if index % 2 == 0:
                device.publish(prefix + "/snapshot", photo_message(mac, event))
            else:
                device.publish(prefix + "/record", binary_chunk(event, "clip.mp4", RECORD, 5, len(RECORD) - 1))
                device.publish(prefix + "/record", binary_chunk(event, "clip.mp4", RECORD, 0, 4))
        send_status(device, mac_key, test_marker="after_burst")
        return
    device.publish(prefix, alarm_message(mac, f"smoke-event-{sequence}"))
    if sequence == 1:
        device.publish(prefix + "/snapshot", photo_message(mac, "smoke-event-base64"))
    device.publish(prefix + "/snapshot", binary_chunk("smoke-event-binary", "fragment.jpg", SNAPSHOT, 4, len(SNAPSHOT) - 1))
    device.publish(prefix + "/snapshot", binary_chunk("smoke-event-binary", "fragment.jpg", SNAPSHOT, 0, 3))
    device.publish(prefix + "/record", binary_chunk("smoke-record", "fragment.mp4", RECORD, 5, len(RECORD) - 1))
    device.publish(prefix + "/record", binary_chunk("smoke-record", "fragment.mp4", RECORD, 0, 4))


def send_protocol_faults(device: Mqtt) -> None:
    prefix, mac, _, _ = CAMERAS["AABBCCDDEE01"]
    wrong_mac = CAMERAS["AABBCCDDEE02"][1]
    device.publish(prefix + "/status", json.dumps({"mac": wrong_mac, "test_marker": "wrong_device"}).encode())
    device.publish(prefix, b"{invalid json")
    bad_checksum = binary_chunk("bad-file", "bad.jpg", SNAPSHOT, 0, len(SNAPSHOT) - 1)
    device.publish(prefix + "/snapshot", bad_checksum[:-1] + b"X")
    device.publish(prefix, alarm_message(mac, "smoke-event-1"))
    device.publish(prefix + "/snapshot", photo_message(mac, "smoke-event-base64"))
    send_status(device, "AABBCCDDEE02", test_marker="after_faults")


def wait_for_broker(broker, port: int, log: Path) -> None:
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline and broker.poll() is None:
        if " running" not in log.read_text(encoding="utf-8", errors="replace"):
            time.sleep(0.05)
            continue
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"local broker did not become ready: {log.read_text(encoding='utf-8', errors='replace')}")


def exercise_dual_push(device: Mqtt, child, scenario: str, upload_ca: Path | None = None) -> int:
    import urllib.parse
    mode_by_event = {53: 1, 55: 0}
    cam1_prefix, cam1_mac, _, _ = CAMERAS["AABBCCDDEE01"]
    stage = 0
    retry_url1 = ""
    deadline = time.monotonic() + 20

    def recv_next_publish(timeout: float = 0.2):
        msg = device.receive(timeout)
        if msg and msg[0] & 0xF0 == 0x30:
            return msg[1], msg[2]
        return None

    def send_s3_event(event_id: str, event_type: str, snapshots: list[str] | None = None,
                      video: str | None = None, retransmit: int = 0) -> None:
        ev = {
            "event_id": event_id,
            "event_type": event_type,
            "mac_address": cam1_mac,
            "retransmit_count": retransmit,
        }
        if snapshots:
            ev["snapshot"] = [{"index": i, "filename": name} for i, name in enumerate(snapshots)]
        if video:
            ev["video_clip"] = {"index": 0, "filename": video}
        device.publish(cam1_prefix, json.dumps(ev).encode())

    def send_cgi_reply(msg_id: str, event_type: int) -> None:
        reply = {
            "msgId": msg_id,
            "mac": cam1_mac,
            "status": 200,
            "format": "json",
            "data": {
                "eventType": event_type,
                "pushAction": {
                    "enable": 1,
                    "filePushMethod": mode_by_event.get(event_type, 0),
                },
            },
        }
        device.publish(cam1_prefix + "/api/v1/downlink", json.dumps(reply).encode())

    while time.monotonic() < deadline:
        pub = recv_next_publish()
        if pub is not None:
            topic, payload = pub
            if topic.startswith("SC411SensingCam/wake/"):
                mac_key = topic.removeprefix("SC411SensingCam/wake/")
                send_camera_data(device, mac_key, scenario)
                if scenario in ("aws-s3", "https-s3"):
                    if topic.startswith("SC411SensingCam/wake/"):
                        if mac_key == "AABBCCDDEE01":
                            stage = 10
                            send_s3_event("s3-direct-1", "Motion Detection", snapshots=["s3a.jpg"], video="s3v.mp4")
                elif topic.startswith("SC411SensingCam/wake/"):
                    if mac_key == "AABBCCDDEE01":
                        stage = 1
                        send_s3_event("dp-general-1", "Scheduled Task", video="sched.mp4")
            elif topic == cam1_prefix + "/api/v1/uplink":
                assert scenario == "dual-push", f"unexpected CGI uplink in {scenario}"
                req = json.loads(payload)
                ev_num = int(req["data"]["eventType"])
                send_cgi_reply(req["msgId"], ev_num)
                if stage == 1 and ev_num == 55:
                    # General mode: send binary chunks on /record, expect NO alarmUpload.
                    device.publish(cam1_prefix + "/record", binary_chunk("dp-general-1", "sched.mp4", RECORD, 0, len(RECORD) - 1))
                    stage = 2
                    send_s3_event("dp-s3-1", "Motion Detection", snapshots=["s0.jpg", "s1.jpg"], video="clip.mp4")
            elif topic == cam1_prefix + "/message":
                cmd = json.loads(payload)
                assert cmd.get("type") == "alarmUpload", cmd
                if stage == 10 and cmd["event_id"] == "s3-direct-1":
                    snap_url = cmd["snapshot"][0]["filename"]
                    vid_url = cmd["video_clip"]["filename"]
                    parsed_snap = urllib.parse.urlsplit(snap_url)
                    if scenario == "https-s3":
                        assert parsed_snap.scheme == "https", snap_url
                        bad_url = f"https://{parsed_snap.netloc}/sc411-put/missing-https-token.jpg"
                        assert put_file(bad_url, b"NOPE", ca=upload_ca) == 404
                    assert put_file(snap_url, SNAPSHOT, expect_continue=True, ca=upload_ca) == 200
                    assert put_file(vid_url, RECORD, expect_continue=True, ca=upload_ca) == 200
                    device.publish(cam1_prefix + "/result", json.dumps({
                        "type": "alarmUploadResult",
                        "event_id": "s3-direct-1",
                        "mac_address": cam1_mac,
                        "snapshot": [{"index": 0, "method": "PUT", "filename": snap_url, "result": "success"}],
                        "video_clip": {"index": 0, "method": "PUT", "filename": vid_url, "result": "success"},
                    }).encode())
                    stage = 99
                elif stage == 2 and cmd["event_id"] == "dp-s3-1":
                    snaps = cmd["snapshot"]
                    vid = cmd["video_clip"]
                    assert len(snaps) == 2 and vid["method"] == "PUT"
                    parsed = urllib.parse.urlsplit(vid["filename"])
                    bad_url = f"{parsed.scheme}://{parsed.netloc}/sc411-put/missing-token.mp4"
                    assert put_file(bad_url, b"NOPE") == 404
                    assert put_file(vid["filename"], b"X", expect_continue=True, content_length_override=10_000_000) == 400
                    assert put_file(snaps[0]["filename"], SNAPSHOT, expect_continue=True) == 200
                    assert put_file(snaps[1]["filename"], SNAPSHOT) == 200
                    assert put_file(vid["filename"], RECORD, expect_continue=True) == 200
                    # Single-use token cannot be overwritten/reused after commit.
                    assert put_file(vid["filename"], RECORD) == 404
                    device.publish(cam1_prefix + "/result", json.dumps({
                        "type": "alarmUploadResult",
                        "event_id": "dp-s3-1",
                        "mac_address": cam1_mac,
                        "snapshot": [
                            {"index": 0, "method": "PUT", "filename": snaps[0]["filename"], "result": "success"},
                            {"index": 1, "method": "PUT", "filename": snaps[1]["filename"], "result": "success"},
                        ],
                        "video_clip": {"index": 0, "method": "PUT", "filename": vid["filename"], "result": "success"},
                    }).encode())
                    # Switch Scheduled Task (55) online from General (0) to AWS S3 (1)!
                    mode_by_event[55] = 1
                    stage = 3
                    send_s3_event("dp-s3-retry", "Scheduled Task", snapshots=["retry.jpg"])
                elif stage == 3 and cmd["event_id"] == "dp-s3-retry":
                    retry_url1 = cmd["snapshot"][0]["filename"]
                    device.publish(cam1_prefix + "/result", json.dumps({
                        "type": "alarmUploadResult",
                        "event_id": "dp-s3-retry",
                        "mac_address": cam1_mac,
                        "snapshot": [{
                            "index": 0, "method": "PUT", "filename": retry_url1,
                            "result": "fail", "reason": "curl res: 7",
                        }],
                    }).encode())
                    stage = 4
                    time.sleep(0.1)
                    assert put_file(retry_url1, SNAPSHOT) == 404
                    send_s3_event("dp-s3-retry", "Scheduled Task", snapshots=["retry.jpg"], retransmit=1)
                elif stage == 4 and cmd["event_id"] == "dp-s3-retry":
                    retry_url2 = cmd["snapshot"][0]["filename"]
                    assert retry_url2 != retry_url1
                    assert put_file(retry_url2, SNAPSHOT, expect_continue=True) == 200
                    device.publish(cam1_prefix + "/result", json.dumps({
                        "type": "alarmUploadResult",
                        "event_id": "dp-s3-retry",
                        "mac_address": cam1_mac,
                        "snapshot": [{"index": 0, "method": "PUT", "filename": retry_url2, "result": "success"}],
                    }).encode())
                    stage = 99
                elif cmd["event_id"] == "dp-general-1":
                    raise AssertionError("Unexpected alarmUpload for General Scheduled Task")
        elif child.poll() is not None:
            return child.returncode
    raise TimeoutError(f"SDK scenario {scenario} did not finish in time (stage={stage})")


def exercise_device(device: Mqtt, child, scenario: str, upload_ca: Path | None = None) -> int:
    if scenario in ("dual-push", "aws-s3", "https-s3"):
        return exercise_dual_push(device, child, scenario, upload_ca=upload_ca)
    seen = set()
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        message = device.receive()
        if message and message[0] & 0xF0 == 0x30:
            _, topic, payload = message
            mac_key = topic.removeprefix("SC411SensingCam/wake/")
            if mac_key not in CAMERAS or payload != b"wake" or mac_key in seen:
                raise AssertionError(f"unexpected or repeated wake publication: {topic}")
            seen.add(mac_key)
            send_camera_data(device, mac_key, scenario)
            if seen == CAMERAS.keys() and scenario == "protocol":
                send_protocol_faults(device)
        elif child.poll() is not None:
            if child.returncode == 0 and seen != CAMERAS.keys():
                raise AssertionError(f"missing wake publication: {CAMERAS.keys() - seen}")
            return child.returncode
    raise TimeoutError(f"SDK scenario {scenario} did not finish in time")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--script", type=Path)
    parser.add_argument("--openssl", type=Path, help="Enable TLS with this OpenSSL executable")
    parser.add_argument("--mosquitto", default=os.environ.get("MOSQUITTO_BIN", "mosquitto"))
    parser.add_argument("--scenario", default="success",
                        choices=("success", "protocol", "bad-ca", "bad-hostname", "burst",
                                 "dual-push", "aws-s3", "https-s3", "general"))
    args = parser.parse_args()
    rejected_tls = args.scenario in ("bad-ca", "bad-hostname")
    if (rejected_tls or args.scenario == "https-s3") and not args.openssl:
        parser.error("TLS scenarios require --openssl")
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]

    with tempfile.TemporaryDirectory(prefix="sc411-native-smoke-") as temp:
        work = Path(temp)
        conf = work / "mosquitto.conf"
        listener = f"listener {port} 127.0.0.1\nallow_anonymous true\nconnection_messages false\nlog_type all\n"
        ca = None
        if args.openssl:
            host = "127.0.0.2" if args.scenario == "bad-hostname" else "127.0.0.1"
            cert, key = certificate(args.openssl, work, "broker", host)
            listener += f"certfile {cert.as_posix()}\nkeyfile {key.as_posix()}\n"
            if args.scenario == "bad-ca":
                ca, _ = certificate(args.openssl, work, "unrelated", "127.0.0.1")
            else:
                ca = cert
        conf.write_text(listener, encoding="utf-8")
        broker_log = work / "broker.log"
        with broker_log.open("wb") as output:
            broker = subprocess.Popen([args.mosquitto, "-c", str(conf)], stdout=output, stderr=subprocess.STDOUT)
        device = None
        child = None
        try:
            wait_for_broker(broker, port, broker_log)
            if not rejected_tls:
                device = Mqtt("127.0.0.1", port, "sc411-device-smoke", ca)
                device.subscribe("SC411SensingCam/wake/+")
                if args.scenario == "dual-push":
                    device.subscribe("/message/api/v1/uplink")
                    device.subscribe("/message-two/api/v1/uplink")
                if args.scenario in ("dual-push", "aws-s3", "https-s3"):
                    device.subscribe("/message/message")
                    device.subscribe("/message-two/message")
            upload_cert = None
            upload_key = None
            if args.scenario == "https-s3":
                upload_cert, upload_key = certificate(args.openssl, work, "upload", "127.0.0.1")
            env = dict(os.environ, SC411_TEST_PORT=str(port), SC411_TEST_ROOT=str(work / "media"),
                       SC411_TEST_CA_FILE=str(ca) if ca else "",
                       SC411_TEST_UPLOAD_CERT=str(upload_cert) if upload_cert else "",
                       SC411_TEST_UPLOAD_KEY=str(upload_key) if upload_key else "",
                       SC411_TEST_SCENARIO=args.scenario)
            command = [str(args.exe)]
            if args.script:
                command.append(str(args.script))
            child = subprocess.Popen(command, env=env)
            result = exercise_device(device, child, args.scenario, upload_ca=upload_cert) if device else child.wait(timeout=12)
            if device and result == 0:
                traffic = broker_log.read_text(encoding="utf-8", errors="replace")
                assert "Received SUBSCRIBE" in traffic, "broker trace did not record subscriptions"
                if args.scenario == "general":
                    assert "/api/v1/" not in traffic, "general-only SDK used a CGI MQTT topic"
                    assert "/result" not in traffic, "general-only SDK subscribed to S3 result topic"
                elif args.scenario in ("aws-s3", "https-s3"):
                    assert "/api/v1/" not in traffic, "explicit aws-s3 SDK used a CGI MQTT topic"
                elif args.scenario != "dual-push":
                    assert "/api/v1/uplink" not in traffic, "adaptive SDK published CGI without media manifest"
            return result
        finally:
            if child and child.poll() is None:
                child.kill()
                child.wait()
            if device:
                device.close()
            broker.terminate()
            broker.wait(timeout=3)


if __name__ == "__main__":
    raise SystemExit(main())
