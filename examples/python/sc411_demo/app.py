import argparse
import hmac
import json
import threading
from dataclasses import asdict
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, unquote, urlsplit

import sc411_mqtt_sdk as sdk


def enum_name(value):
    return value.name


def media_json(media):
    return {
        "id": media.id,
        "device_id": media.device_id,
        "event_id": media.event_id,
        "kind": enum_name(media.kind),
        "relative_path": media.relative_path.as_posix(),
        "source_name": media.source_name,
        "size_bytes": media.size_bytes,
        "received_at_ms": media.received_at_ms,
    }


def wake_json(wake):
    return {
        "request_id": wake.request_id,
        "device_id": wake.device_id,
        "state": enum_name(wake.state),
        "updated_at_ms": wake.updated_at_ms,
        "error": wake.error,
    }


def alarm_json(alarm):
    return {
        "device_id": alarm.device_id,
        "event_id": alarm.event_id,
        "event_type": alarm.event_type,
        "received_at_ms": alarm.received_at_ms,
        "json": alarm.json,
    }


def make_config(values):
    config = sdk.Config()
    broker = values["broker"]
    config.broker.host = broker["host"]
    config.broker.port = broker.get("port", 1883)
    config.broker.client_id = broker["client_id"]
    config.broker.username = broker.get("username", "")
    config.broker.password = broker.get("password", "")
    config.broker.ca_file = broker.get("ca_file", "")
    config.discovery_topic = values["discovery_topic"]
    config.discovery_wake_prefix = values.get("wake_prefix", "SC411SensingCam")
    config.application_topic = values["app_topic"]

    storage = values["storage"]
    config.storage.root_dir = storage["root_dir"]
    for name in ("snapshot", "record"):
        quota = getattr(config.storage, name)
        quota.retention_days = storage[name]["retention_days"]
        quota.max_bytes = storage[name]["max_bytes"]
    config.storage.max_media_bytes = storage["max_media_bytes"]
    config.storage.assembly_timeout_ms = storage["assembly_timeout_ms"]
    config.storage.min_free_bytes = storage.get("min_free_bytes", 0)

    upload = values.get("http_upload")
    if upload is not None:
        if not isinstance(upload, dict):
            raise ValueError("http_upload must be a JSON object")
        if "enabled" in upload:
            if not isinstance(upload["enabled"], bool):
                raise ValueError("http_upload.enabled must be a boolean")
            config.http_upload.enabled = upload["enabled"]
        if "mode" in upload:
            mode_map = {
                "adaptive": sdk.MediaPushMode.adaptive,
                "general": sdk.MediaPushMode.general,
                "aws_s3": sdk.MediaPushMode.aws_s3,
            }
            if upload["mode"] not in mode_map:
                raise ValueError("http_upload.mode must be adaptive, general, or aws_s3")
            config.http_upload.mode = mode_map[upload["mode"]]
        if "bind_host" in upload:
            if not isinstance(upload["bind_host"], str):
                raise ValueError("http_upload.bind_host must be a string")
            config.http_upload.bind_host = upload["bind_host"]
        if "port" in upload:
            port_val = upload["port"]
            if isinstance(port_val, bool) or not isinstance(port_val, int) or not 0 <= port_val <= 65535:
                raise ValueError("http_upload.port must be an integer from 0 through 65535")
            config.http_upload.port = port_val
        if "advertise_host" in upload:
            if not isinstance(upload["advertise_host"], str):
                raise ValueError("http_upload.advertise_host must be a string")
            config.http_upload.advertise_host = upload["advertise_host"]
        if "advertise_port" in upload:
            adv_port = upload["advertise_port"]
            if isinstance(adv_port, bool) or not isinstance(adv_port, int) or not 0 <= adv_port <= 65535:
                raise ValueError("http_upload.advertise_port must be an integer from 0 through 65535")
            config.http_upload.advertise_port = adv_port
        if "advertise_scheme" in upload:
            if not isinstance(upload["advertise_scheme"], str):
                raise ValueError("http_upload.advertise_scheme must be a string")
            config.http_upload.advertise_scheme = upload["advertise_scheme"]
        if "request_ttl_ms" in upload:
            ttl = upload["request_ttl_ms"]
            if isinstance(ttl, bool) or not isinstance(ttl, int) or not 1 <= ttl <= 86_400_000:
                raise ValueError("http_upload.request_ttl_ms must be an integer from 1 through 86400000")
            config.http_upload.request_ttl_ms = ttl
        if "cgi_timeout_ms" in upload:
            cgi_ms = upload["cgi_timeout_ms"]
            if isinstance(cgi_ms, bool) or not isinstance(cgi_ms, int) or not 1 <= cgi_ms <= 60_000:
                raise ValueError("http_upload.cgi_timeout_ms must be an integer from 1 through 60000")
            config.http_upload.cgi_timeout_ms = cgi_ms
        if "tls_cert_file" in upload:
            if not isinstance(upload["tls_cert_file"], str):
                raise ValueError("http_upload.tls_cert_file must be a string")
            config.http_upload.tls_cert_file = upload["tls_cert_file"]
        if "tls_key_file" in upload:
            if not isinstance(upload["tls_key_file"], str):
                raise ValueError("http_upload.tls_key_file must be a string")
            config.http_upload.tls_key_file = upload["tls_key_file"]
    return config


def make_handler(client, token, root_dir):
    storage_root = Path(root_dir).resolve()

    class Handler(BaseHTTPRequestHandler):
        timeout = 5

        def send_json(self, status, value):
            payload = json.dumps(value, ensure_ascii=False).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        def require_token(self):
            authorization = self.headers.get("Authorization", "")
            if not hmac.compare_digest(authorization, f"Bearer {token}"):
                self.send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                return False
            return True

        def known_device(self, device_id):
            if any(device.id == device_id for device in client.list_devices()):
                return True
            self.send_json(HTTPStatus.NOT_FOUND, {"error": "device not found"})
            return False

        def do_GET(self):
            request = urlsplit(self.path)
            path = request.path
            query = parse_qs(request.query)
            if path == "/healthz":
                self.send_json(HTTPStatus.OK, {"connected": client.connected(),
                                               "media_queue": client.get_media_queue_stats()})
                return
            if not self.require_token():
                return
            if path == "/v1/storage/quotas":
                snapshot, record = client.get_storage_quotas()
                self.send_json(HTTPStatus.OK, {"snapshot": asdict(snapshot), "record": asdict(record)})
                return

            parts = [unquote(part) for part in path.strip("/").split("/")]
            if parts == ["v1", "devices"]:
                self.send_json(HTTPStatus.OK, [
                    {
                        "id": device.id,
                        "serial_number": device.serial_number,
                        "mac": device.mac,
                        "last_seen_at_ms": device.last_seen_at_ms,
                    }
                    for device in client.list_devices()
                ])
                return
            if parts == ["v1", "alarms"]:
                query = parse_qs(request.query, keep_blank_values=True)
                try:
                    if query.keys() - {"cursor", "device_id", "limit", "wait_ms"}:
                        raise ValueError("Unknown alarm feed query parameter")
                    cursor_values = query.get("cursor", [""])
                    device_values = query.get("device_id", [""])
                    limit_values = query.get("limit", ["100"])
                    wait_values = query.get("wait_ms", ["0"])
                    if any(len(values) != 1 for values in (
                        cursor_values, device_values, limit_values, wait_values
                    )):
                        raise ValueError("Alarm query parameters must appear once")
                    if not all(value.isascii() and value.isdecimal()
                               for value in (limit_values[0], wait_values[0])):
                        raise ValueError("limit and wait_ms must be decimal integers")
                    limit = int(limit_values[0])
                    wait_ms = int(wait_values[0])
                    page = client.get_alarm_feed(
                        cursor_values[0], device_values[0], limit, wait_ms
                    )
                except sdk.AlarmCursorExpired as error:
                    self.send_json(HTTPStatus.GONE, {"error": str(error)})
                    return
                except sdk.AlarmWaitLimitReached as error:
                    self.send_json(HTTPStatus.TOO_MANY_REQUESTS, {"error": str(error)})
                    return
                except (TypeError, ValueError) as error:
                    self.send_json(HTTPStatus.BAD_REQUEST, {"error": str(error)})
                    return
                self.send_json(HTTPStatus.OK, {
                    "events": [alarm_json(alarm) for alarm in page.events],
                    "next_cursor": page.next_cursor,
                })
                return
            if len(parts) == 4 and parts[:2] == ["v1", "devices"]:
                device_id = parts[2]
                if not self.known_device(device_id):
                    return
                if parts[3] == "status":
                    status = client.get_device_status(device_id)
                    if status is None:
                        self.send_json(HTTPStatus.NOT_FOUND, {"error": "status unavailable"})
                    else:
                        self.send_json(HTTPStatus.OK, {
                            "device_id": status.device_id,
                            "received_at_ms": status.received_at_ms,
                            "json": status.json,
                        })
                    return
                if parts[3] == "alarms":
                    self.send_json(HTTPStatus.OK, [
                        alarm_json(alarm)
                        for alarm in client.list_alarm_events(device_id)
                    ])
                    return
            if parts == ["v1", "media"]:
                media_filter = sdk.MediaFilter()
                media_filter.device_id = query.get("device_id", [""])[0]
                kind = query.get("kind", [""])[0]
                if kind == "snapshot":
                    media_filter.kind = sdk.MediaKind.snapshot
                elif kind == "record":
                    media_filter.kind = sdk.MediaKind.record
                elif kind:
                    self.send_json(HTTPStatus.BAD_REQUEST, {"error": "kind must be snapshot or record"})
                    return
                try:
                    limit = int(query.get("limit", [100])[0])
                    offset = int(query.get("offset", [0])[0])
                    if not 0 <= limit <= 10000 or not 0 <= offset <= 9007199254740991:
                        raise ValueError("limit must be 0..10000 and offset must be 0..9007199254740991")
                    media_filter.limit = limit
                    media_filter.offset = offset
                except (ValueError, TypeError, OverflowError) as error:
                    self.send_json(HTTPStatus.BAD_REQUEST, {"error": str(error)})
                    return
                self.send_json(HTTPStatus.OK, [media_json(item) for item in client.list_media(media_filter)])
                return
            if len(parts) == 4 and parts[:2] == ["v1", "media"] and parts[3] == "download":
                media = client.get_media(parts[2])
                if media is None:
                    self.send_json(HTTPStatus.NOT_FOUND, {"error": "media not found"})
                    return
                target = (storage_root / media.relative_path).resolve()
                if not target.is_relative_to(storage_root):
                    self.send_json(HTTPStatus.NOT_FOUND, {"error": "media file not found"})
                    return
                try:
                    stream = target.open("rb")
                except OSError:
                    self.send_json(HTTPStatus.NOT_FOUND, {"error": "media file not found"})
                    return
                with stream:
                    stream.seek(0, 2)
                    size = stream.tell()
                    stream.seek(0)
                    self.send_response(HTTPStatus.OK)
                    self.send_header("Content-Type", "application/octet-stream")
                    self.send_header("Content-Length", str(size))
                    self.send_header("Content-Disposition", f'attachment; filename="{target.name}"')
                    self.end_headers()
                    while block := stream.read(1024 * 1024):
                        self.wfile.write(block)
                return
            if len(parts) == 3 and parts[:2] == ["v1", "wakes"]:
                wake = client.get_wake_request(parts[2])
                if wake is None:
                    self.send_json(HTTPStatus.NOT_FOUND, {"error": "wake request not found"})
                else:
                    self.send_json(HTTPStatus.OK, wake_json(wake))
                return
            self.send_json(HTTPStatus.NOT_FOUND, {"error": "route not found"})

        def read_json(self):
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 <= length <= 1024 * 1024:
                raise ValueError("Content-Length must be from 0 to 1048576")
            body = json.loads(self.rfile.read(length) or b"{}")
            if not isinstance(body, dict):
                raise ValueError("request body must be an object")
            return body

        def do_PUT(self):
            if not self.require_token():
                return
            if urlsplit(self.path).path != "/v1/storage/quotas":
                self.send_json(HTTPStatus.NOT_FOUND, {"error": "route not found"})
                return
            try:
                body = self.read_json()
                if body.keys() != {"snapshot", "record"}:
                    raise ValueError("Expected snapshot and record quotas")
                quotas = {}
                for name, quota in body.items():
                    if not isinstance(quota, dict) or quota.keys() != {"retention_days", "max_bytes"}:
                        raise ValueError("Quota must contain retention_days and max_bytes")
                    days, size = quota["retention_days"], quota["max_bytes"]
                    if (type(days) not in (int, float) or not 1 <= days <= 4294967295 or int(days) != days
                            or type(size) not in (int, float) or not 1 <= size <= 9007199254740991
                            or int(size) != size):
                        raise ValueError("retention_days and max_bytes must be positive integers within range")
                    quotas[name] = sdk.MediaQuota(int(days), int(size))
                client.set_storage_quotas(quotas["snapshot"], quotas["record"])
            except ValueError as error:
                self.send_json(HTTPStatus.BAD_REQUEST, {"error": str(error)})
                return
            self.send_json(HTTPStatus.OK, {name: asdict(quota) for name, quota in quotas.items()})

        def do_POST(self):
            if not self.require_token():
                return
            parts = [unquote(part) for part in urlsplit(self.path).path.strip("/").split("/")]
            if len(parts) != 4 or parts[:2] != ["v1", "devices"] or parts[3] != "wake":
                self.send_json(HTTPStatus.NOT_FOUND, {"error": "route not found"})
                return
            device_id = parts[2]
            if not self.known_device(device_id):
                return
            try:
                body = self.read_json()
                request_id = body.get("request_id")
                if not isinstance(request_id, str) or not request_id:
                    raise ValueError("request_id must be a non-empty string")
                expires_at_ms = body.get("expires_at_ms", 0)
                if (isinstance(expires_at_ms, bool) or not isinstance(expires_at_ms, int)
                        or expires_at_ms < 0 or expires_at_ms > 9007199254740991):
                    raise ValueError("expires_at_ms must be an integer from 0 to 9007199254740991")
                wake = client.wake(device_id, request_id, expires_at_ms)
            except (KeyError, json.JSONDecodeError, TypeError) as error:
                self.send_json(HTTPStatus.BAD_REQUEST, {"error": str(error)})
                return
            except ValueError as error:
                message = str(error)
                lowered = message.lower()
                if "belongs to another device" in lowered or "conflict" in lowered:
                    status = HTTPStatus.CONFLICT
                elif "unknown device" in lowered:
                    status = HTTPStatus.NOT_FOUND
                else:
                    status = HTTPStatus.BAD_REQUEST
                self.send_json(status, {"error": message})
                return
            except RuntimeError as error:
                message = str(error)
                status = HTTPStatus.CONFLICT if "conflict" in message.lower() else HTTPStatus.SERVICE_UNAVAILABLE
                self.send_json(status, {"error": message})
                return
            state = enum_name(wake.state)
            status = {
                "expired": HTTPStatus.GONE,
                "failed": HTTPStatus.SERVICE_UNAVAILABLE,
                "delivery_unknown": HTTPStatus.SERVICE_UNAVAILABLE,
            }.get(state, HTTPStatus.ACCEPTED)
            self.send_json(status, wake_json(wake))

        def log_message(self, format_string, *args):
            print(f"HTTP {self.address_string()} {format_string % args}", flush=True)

    return Handler


def load_config(path):
    with Path(path).open("r", encoding="utf-8") as stream:
        return json.load(stream)


def main():
    parser = argparse.ArgumentParser(description="SC411 native MQTT Python demo")
    parser.add_argument("--config", required=True, help="JSON configuration path")
    parser.add_argument("--headless", action="store_true", help="do not print SDK events")
    arguments = parser.parse_args()
    values = load_config(arguments.config)
    http_config = values["http"]
    token = http_config.get("token")
    if not isinstance(token, str) or not token:
        raise ValueError("http.token must be a non-empty string")
    config = make_config(values)
    client = sdk.Client(config)
    stop_events = threading.Event()

    def event_loop():
        while not stop_events.is_set():
            for event in client.poll_events(500):
                if not arguments.headless:
                    print(f"{enum_name(event.kind)} {event.device_id} {event.id} {event.detail}", flush=True)

    server = ThreadingHTTPServer(("127.0.0.1", http_config.get("port", 8090)),
                                 make_handler(client, token, config.storage.root_dir))
    server.daemon_threads = True
    event_thread = None
    try:
        client.start()
        event_thread = threading.Thread(target=event_loop, name="sc411-events", daemon=True)
        event_thread.start()
        print(f"SC411 Demo API: http://127.0.0.1:{server.server_port}", flush=True)
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        stop_events.set()
        if event_thread is not None:
            event_thread.join(timeout=2)
        client.stop()
        server.server_close()


if __name__ == "__main__":
    main()
