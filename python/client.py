"""Pure Python MQTT client for SC411 native topics."""
from __future__ import annotations

import concurrent.futures
import ipaddress
import json
import re
import secrets
import ssl
import threading
import time
from collections import deque
from dataclasses import replace

import paho.mqtt.client as mqtt

from .models import (
    Alarm,
    AlarmPage,
    Config,
    Device,
    DeviceIdSource,
    DeviceStatus,
    Event,
    EventKind,
    HttpUploadConfig,
    MediaFilter,
    MediaKind,
    MediaPushMode,
    MediaQuota,
    WakeRequest,
    WakeState,
)
from .put_listener import PutListener
from .storage import Storage


class AlarmCursorExpired(ValueError):
    """The alarm feed no longer retains the requested cursor."""

    def __init__(self, restart_cursor: str):
        super().__init__("Alarm cursor expired; restart from the oldest retained alarm")
        self.restart_cursor = restart_cursor


class AlarmWaitLimitReached(RuntimeError):
    """All available long-poll alarm wait slots are occupied."""


_ALARM_CURSOR = re.compile(r"([0-9a-f]{32})-([0-9]+)\Z")
_ALARM_FEED_SIZE = 1024
_ALARM_WAIT_LIMIT = 8


def _now_ms() -> int:
    return time.time_ns() // 1_000_000


def _normalize_mac(value: str) -> str:
    mac = value.replace(":", "").replace("-", "").upper()
    return mac if re.fullmatch(r"[0-9A-F]{12}", mac) else ""


def _path_key(value: str) -> str:
    if (
        not value
        or value.endswith((".", " "))
        or any(char in value for char in '<>:"/\\|?*')
        or any(ord(char) < 32 or ord(char) > 126 for char in value)
    ):
        raise ValueError("Invalid device ID path segment")
    key = value.upper()
    stem = key.split(".", 1)[0]
    if stem in {"CON", "PRN", "AUX", "NUL"} or re.fullmatch(r"(COM|LPT)[0-9]", stem):
        raise ValueError("Device ID uses a reserved Windows name")
    return key


def _validate_publish_topic(topic: str) -> None:
    if not topic or chr(0) in topic or "+" in topic or "#" in topic:
        raise ValueError("Invalid MQTT topic")


def _validate_subscription_filter(topic_filter: str) -> None:
    if not topic_filter or chr(0) in topic_filter:
        raise ValueError("Invalid SC411 discovery topic filter")
    segments = topic_filter.split("/")
    for index, segment in enumerate(segments):
        if "+" in segment and segment != "+":
            raise ValueError("Invalid SC411 discovery topic filter")
        if "#" in segment and (segment != "#" or index != len(segments) - 1):
            raise ValueError("Invalid SC411 discovery topic filter")


def _reason_failed(reason_code) -> bool:
    if hasattr(reason_code, "is_failure"):
        return bool(reason_code.is_failure)
    return getattr(reason_code, "value", reason_code) >= 128


def _reason_text(reason_code) -> str:
    return str(reason_code)


def _valid_ipv4(value: str) -> bool:
    if not value:
        return False
    try:
        addr = ipaddress.IPv4Address(value)
    except ValueError:
        return False
    return int(addr) != 0


def _valid_advertise_host(host: str) -> bool:
    if not host or len(host) > 253:
        return False
    if _valid_ipv4(host):
        return True
    if host.startswith(".") or host.endswith("."):
        return False
    for label in host.split("."):
        if not label or len(label) > 63 or label.startswith("-") or label.endswith("-"):
            return False
        if not re.fullmatch(r"[A-Za-z0-9-]+", label):
            return False
    return True


def _action_number(event_type: str) -> int:
    mapping = {
        "Motion Detection": 53,
        "Scheduled Task": 55,
        "Noise Detection": 54,
        "Tamper Detection": 56,
        "PIR Overtrigger Alert": 58,
        "Data Usage Alert": 50,
        "Low Power": 49,
        "Low Battery Health": 49,
        "Battery Malfunction": 49,
        "No SD Card": 57,
    }
    if event_type in mapping:
        return mapping[event_type]
    if event_type.startswith("SD Card "):
        return 57
    return 0


def _sanitize_token_extension(source_name: str, kind: MediaKind) -> str:
    if "." in source_name:
        ext = "." + source_name.rsplit(".", 1)[-1].lower()
        if kind is MediaKind.snapshot and ext in {".jpg", ".jpeg", ".png"}:
            return ext
        if kind is MediaKind.record and ext in {".mp4", ".mkv", ".avi", ".ts", ".mov"}:
            return ext
    return ".jpg" if kind is MediaKind.snapshot else ".mp4"


def _extract_camera_ip(status_json: str) -> str:
    if not status_json:
        return ""
    try:
        data = json.loads(status_json)
    except (json.JSONDecodeError, ValueError):
        return ""
    if not isinstance(data, dict):
        return ""
    wifi = data.get("wifiSta")
    item = wifi.get("connectItem") if isinstance(wifi, dict) else None
    if isinstance(item, dict):
        connected = item.get("connected")
        disconnected = connected is False or connected == 0
        ip = item.get("ipAddress")
        if not disconnected and isinstance(ip, str) and _valid_ipv4(ip):
            return ip
    cellular = data.get("cellularStatus")
    if isinstance(cellular, dict):
        ip = cellular.get("ipaddr")
        if isinstance(ip, str) and _valid_ipv4(ip):
            return ip
    return ""


_MAX_SNAPSHOTS_PER_ALARM = 32
_MAX_UPLOAD_QUEUE = 1024
_MAX_UPLOAD_TARGETS = 4096
_UPLOAD_WORKERS = 16


def _extract_alarm_media(value: dict, event_id: str) -> list[tuple[MediaKind, int, str]]:
    items: list[tuple[MediaKind, int, str]] = []
    snapshots = value.get("snapshot")
    if isinstance(snapshots, list):
        for pos, item in enumerate(snapshots[:_MAX_SNAPSHOTS_PER_ALARM]):
            if isinstance(item, str) and item:
                items.append((MediaKind.snapshot, pos, item))
            elif isinstance(item, dict):
                raw_idx = item.get("index")
                name = item.get("filename") if isinstance(item.get("filename"), str) else item.get("file_name")
                name = name if isinstance(name, str) else ""
                has_idx = isinstance(raw_idx, int) and not isinstance(raw_idx, bool)
                if not has_idx and not name:
                    continue
                idx = raw_idx if has_idx and raw_idx >= 0 else pos
                if not name:
                    name = f"{event_id}_{idx}.jpg"
                items.append((MediaKind.snapshot, idx, name))
    video = value.get("video_clip")
    if isinstance(video, dict):
        raw_idx = video.get("index")
        name = video.get("filename") if isinstance(video.get("filename"), str) else video.get("file_name")
        name = name if isinstance(name, str) else ""
        has_idx = isinstance(raw_idx, int) and not isinstance(raw_idx, bool)
        if has_idx or name:
            idx = raw_idx if has_idx and raw_idx >= 0 else 0
            if not name:
                name = f"{event_id}_{idx}.mp4"
            items.append((MediaKind.record, idx, name))
    return items


class Client:
    """Connect to a broker and receive SC411 status, alarms, and media."""

    def __init__(self, config: Config):
        self._config = config
        broker = config.broker
        if not broker.host or not broker.client_id or not broker.port:
            raise ValueError("Broker host, client ID, port and device routes or discovery are required")
        if not config.devices and not config.discovery_topic:
            raise ValueError("Broker host, client ID, port and device routes or discovery are required")

        if config.discovery_topic:
            _validate_subscription_filter(config.discovery_topic)
            if config.discovery_wake_prefix:
                _validate_publish_topic(config.discovery_wake_prefix + "/wake/001122AABBCC")

        if config.http_upload.enabled:
            scheme = config.http_upload.advertise_scheme.lower()
            if scheme not in {"http", "https"}:
                raise ValueError("HTTP upload advertise_scheme must be http or https")
            if (
                isinstance(config.http_upload.request_ttl_ms, bool)
                or config.http_upload.request_ttl_ms <= 0
                or isinstance(config.http_upload.cgi_timeout_ms, bool)
                or config.http_upload.cgi_timeout_ms <= 0
            ):
                raise ValueError("HTTP upload timeouts must be positive")
            if config.http_upload.bind_host and config.http_upload.bind_host != "0.0.0.0":
                if not _valid_ipv4(config.http_upload.bind_host):
                    raise ValueError("Invalid HTTP upload bind_host IPv4 address")
            if config.http_upload.advertise_host and not _valid_advertise_host(config.http_upload.advertise_host):
                raise ValueError("Invalid HTTP upload advertise_host")
            has_cert = bool(config.http_upload.tls_cert_file)
            has_key = bool(config.http_upload.tls_key_file)
            if has_cert != has_key:
                raise ValueError("Both tls_cert_file and tls_key_file are required for HTTPS upload TLS")
            if has_cert and scheme != "https":
                raise ValueError("tls_cert_file and tls_key_file require advertise_scheme='https'")
            if scheme == "https" and not has_cert and not config.http_upload.advertise_host:
                raise ValueError(
                    "advertise_scheme='https' without TLS certificate requires explicit advertise_host"
                )

        self._routes: dict[str, tuple[str, list[int]]] = {}
        self._devices: list[Device] = []
        self._wake_topics: dict[str, str] = {}
        self._device_alarm_prefixes: dict[str, str] = {}
        ids: set[str] = set()
        macs: set[str] = set()
        serials: set[str] = set()
        for camera in config.devices:
            mac = _normalize_mac(camera.mac)
            device_id = mac if camera.id_source == DeviceIdSource.mac else camera.serial_number
            if not mac or not camera.alarm_prefix or not camera.wake_prefix:
                raise ValueError("Each device requires its MAC, alarm prefix and wake prefix")
            key = _path_key(device_id)
            if key in ids or mac in macs or (camera.serial_number and camera.serial_number in serials):
                raise ValueError("Duplicate SC411 identity")
            ids.add(key)
            macs.add(mac)
            if camera.serial_number:
                serials.add(camera.serial_number)

            self._add_route(camera.alarm_prefix, "alarm")
            self._add_route(camera.alarm_prefix + "/status", "status")
            self._add_route(camera.alarm_prefix + "/snapshot", "snapshot")
            self._add_route(camera.alarm_prefix + "/record", "record")
            if self._http_upload_active():
                self._add_route(camera.alarm_prefix + "/result", "upload_result")
                if config.http_upload.mode == MediaPushMode.adaptive:
                    self._add_route(camera.alarm_prefix + "/api/v1/downlink", "cgi_downlink")
            wake_topic = camera.wake_prefix + "/wake/" + mac
            _validate_publish_topic(wake_topic)
            self._wake_topics[device_id] = wake_topic
            self._device_alarm_prefixes[device_id] = camera.alarm_prefix
            self._devices.append(Device(device_id, camera.serial_number, mac))

        self._application_request = ""
        self._application_result = ""
        if config.application_topic:
            self._application_request = config.application_topic + "/wake/request"
            self._application_result = config.application_topic + "/wake/result"
            _validate_publish_topic(self._application_request)
            _validate_publish_topic(self._application_result)
            if self._application_request in self._routes or self._application_result in self._routes:
                raise ValueError("Application and device topics overlap")

        self._discovered_routes: dict[str, int] = {}
        self._conflicting_routes: set[str] = set()
        self._statuses: dict[str, DeviceStatus] = {}
        self._alarms: dict[tuple[str, str], Alarm] = {}
        self._alarm_feed: deque[tuple[int, Alarm]] = deque()
        self._alarm_epoch = secrets.token_hex(16)
        self._alarm_sequence = 0
        self._alarm_waiters = 0
        self._requests: dict[str, WakeRequest] = {}
        self._publishing: dict[int, tuple[str, int]] = {}
        self._application_pending: set[str] = set()
        self._pending_subscriptions: set[int] = set()
        self._subscription_failed = False
        self._ready = False
        self._storage: Storage | None = None
        self._mqtt: mqtt.Client | None = None
        self._writer: threading.Thread | None = None
        self._writer_stopping = False
        self._stopping = False
        self._lock = threading.RLock()
        self._storage_lock = threading.Lock()
        self._lifecycle_lock = threading.Lock()
        self._media_changed = threading.Condition(self._lock)
        self._media_queue: deque[tuple[str, MediaKind, bytes, int]] = deque()
        self._media_bytes = 0
        self._media_peak = 0
        self._media_dropped = 0
        self._events: deque[Event] = deque()
        self._dropped_events = False
        self._event_changed = threading.Condition(self._lock)
        self._put_listener = PutListener()
        self._upload_executor: concurrent.futures.ThreadPoolExecutor | None = None
        self._upload_pending = 0
        self._upload_dropped = 0
        self._pending_cgi: dict[str, tuple[str, threading.Event, list[str]]] = {}
        self._cgi_inflight: dict[tuple[str, int], tuple[threading.Event, list[str]]] = {}
        self._cgi_timeout_until: dict[str, float] = {}
        self._upload_targets: dict[tuple[str, str, MediaKind, int], list[object]] = {}

    def _http_upload_active(self) -> bool:
        return (
            self._config.http_upload.enabled
            and self._config.http_upload.mode != MediaPushMode.general
        )

    def http_upload_port(self) -> int:
        return self._put_listener.port

    def _add_route(self, topic: str, kind: str) -> None:
        _validate_publish_topic(topic)
        existing = self._routes.get(topic)
        if existing and existing[0] != kind:
            raise ValueError("Ambiguous MQTT topic roles")
        if existing:
            existing[1].append(len(self._devices))
        else:
            self._routes[topic] = (kind, [len(self._devices)])

    def start(self) -> None:
        with self._lifecycle_lock:
            with self._lock:
                if self._mqtt is not None:
                    return
                self._events.clear()
                self._dropped_events = False
                self._ready = False
                self._stopping = False
                self._writer_stopping = False
                self._media_peak = self._media_dropped = 0

            storage = Storage(self._config.storage)
            client = None
            upload_executor = None
            try:
                storage.maintain(_now_ms())
                if self._http_upload_active():
                    self._put_listener.start(
                        self._config.http_upload.bind_host,
                        self._config.http_upload.port,
                        self._config.http_upload.tls_cert_file,
                        self._config.http_upload.tls_key_file,
                    )
                    upload_executor = concurrent.futures.ThreadPoolExecutor(
                        max_workers=_UPLOAD_WORKERS,
                        thread_name_prefix="sc411-upload-ctrl",
                    )
                client = mqtt.Client(
                    callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
                    client_id=self._config.broker.client_id,
                    protocol=mqtt.MQTTv311,
                    reconnect_on_failure=False,
                )
                if self._config.broker.username:
                    client.username_pw_set(
                        self._config.broker.username,
                        self._config.broker.password,
                    )
                if self._config.broker.ca_file:
                    client.tls_set(
                        ca_certs=str(self._config.broker.ca_file),
                        cert_reqs=ssl.CERT_REQUIRED,
                        tls_version=ssl.PROTOCOL_TLS_CLIENT,
                    )
                    client.tls_insecure_set(False)

                client.on_connect = self._on_connect
                client.on_connect_fail = self._on_connect_fail
                client.on_disconnect = self._on_disconnect
                client.on_subscribe = self._on_subscribe
                client.on_message = self._on_message
                client.on_publish = self._on_publish
                client.connect(self._config.broker.host, self._config.broker.port, 30)
                worker = threading.Thread(
                    target=self._write_media,
                    args=(storage,),
                    name="sc411-storage-writer",
                    daemon=True,
                )
                with self._lock:
                    self._mqtt = client
                    self._upload_executor = upload_executor
                    self._upload_pending = 0
                    self._upload_dropped = 0
                    self._pending_cgi.clear()
                    self._cgi_inflight.clear()
                    self._cgi_timeout_until.clear()
                    self._upload_targets.clear()
                    with self._storage_lock:
                        self._storage = storage
                    client.loop_start()
                    worker.start()
                    self._writer = worker
            except BaseException as error:
                if client is not None:
                    client.disconnect()
                    client.loop_stop()
                if upload_executor is not None:
                    upload_executor.shutdown(wait=True)
                self._put_listener.stop()
                with self._lock:
                    self._mqtt = None
                    self._upload_executor = None
                    self._pending_cgi.clear()
                    self._cgi_inflight.clear()
                    self._cgi_timeout_until.clear()
                    self._upload_targets.clear()
                    self._upload_pending = 0
                    self._media_queue.clear()
                    self._media_bytes = 0
                with self._storage_lock:
                    storage.close()
                    self._storage = None
                if isinstance(error, (OSError, ValueError, RuntimeError)):
                    raise RuntimeError(str(error)) from error
                raise

    def stop(self) -> None:
        with self._lifecycle_lock:
            with self._lock:
                client = self._mqtt
                if client is None:
                    return
                self._stopping = True
                self._ready = False
                for _, event, _ in self._pending_cgi.values():
                    event.set()
                for event, _ in self._cgi_inflight.values():
                    event.set()
                upload_executor = self._upload_executor
                self._upload_executor = None
                self._event_changed.notify_all()

            try:
                client.disconnect()
                client.loop_stop()
            finally:
                if upload_executor is not None:
                    upload_executor.shutdown(wait=True)
                self._put_listener.stop()
                with self._media_changed:
                    self._writer_stopping = True
                    self._media_changed.notify()
                self._writer.join()
                with self._lock:
                    self._mqtt = None
                    self._writer = None
                    self._pending_subscriptions.clear()
                    self._publishing.clear()
                    self._application_pending.clear()
                    self._pending_cgi.clear()
                    self._cgi_inflight.clear()
                    self._cgi_timeout_until.clear()
                    self._upload_targets.clear()
                    self._upload_pending = 0
                    self._event_changed.notify_all()
                with self._storage_lock:
                    self._storage.close()
                    self._storage = None

    def close(self) -> None:
        self.stop()

    def __enter__(self) -> Client:
        self.start()
        return self

    def __exit__(self, exc_type, exc_value, traceback) -> None:
        self.stop()

    def connected(self) -> bool:
        with self._lock:
            return self._ready

    def list_devices(self) -> list[Device]:
        with self._lock:
            return list(self._devices)

    def wake(
        self,
        device_id: str,
        request_id: str,
        expires_at_ms: int = 0,
    ) -> WakeRequest:
        with self._lock:
            return self._submit_wake(device_id, request_id, expires_at_ms)

    def get_wake_request(self, request_id: str) -> WakeRequest | None:
        with self._lock:
            return self._requests.get(request_id)

    def get_device_status(self, device_id: str) -> DeviceStatus | None:
        with self._lock:
            return self._statuses.get(device_id)

    def list_alarm_events(self, device_id: str = "") -> list[Alarm]:
        with self._lock:
            return sorted(
                (
                    alarm
                    for (alarm_device, _), alarm in self._alarms.items()
                    if not device_id or alarm_device == device_id
                ),
                key=lambda alarm: alarm.received_at_ms,
            )

    def get_alarm_feed(
        self,
        cursor: str = "",
        device_id: str = "",
        limit: int = 100,
        wait_ms: int = 0,
    ) -> AlarmPage:
        if isinstance(limit, bool) or not isinstance(limit, int) or not 1 <= limit <= 500:
            raise ValueError("limit must be an integer from 1 to 500")
        if isinstance(wait_ms, bool) or not isinstance(wait_ms, int) or not 0 <= wait_ms <= 20_000:
            raise ValueError("wait_ms must be an integer from 0 to 20000")
        if not isinstance(cursor, str):
            raise ValueError("Malformed alarm cursor")

        deadline = time.monotonic() + wait_ms / 1000
        with self._event_changed:
            start_sequence = self._alarm_start_sequence(cursor)
            if wait_ms and not self._alarms_after(start_sequence, device_id):
                if self._alarm_waiters >= _ALARM_WAIT_LIMIT:
                    raise AlarmWaitLimitReached("Too many alarm long-poll requests")
                self._alarm_waiters += 1
                try:
                    while (
                        self._mqtt is not None
                        and not self._stopping
                        and not self._alarms_after(start_sequence, device_id)
                    ):
                        remaining = deadline - time.monotonic()
                        if remaining <= 0:
                            break
                        self._event_changed.wait(remaining)
                        self._alarm_validate_sequence(start_sequence)
                finally:
                    self._alarm_waiters -= 1

            events = self._alarms_after(start_sequence, device_id, limit)
            if events:
                next_cursor = self._make_alarm_cursor(events[-1][0])
                return AlarmPage([alarm for _, alarm in events], next_cursor)
            return AlarmPage([], self._make_alarm_cursor(start_sequence))

    def _alarm_start_sequence(self, cursor: str) -> int:
        if not cursor:
            return self._alarm_feed[0][0] - 1 if self._alarm_feed else 0
        match = _ALARM_CURSOR.fullmatch(cursor)
        if not match:
            raise ValueError("Malformed alarm cursor")
        epoch, value = match.groups()
        sequence = int(value)
        if epoch != self._alarm_epoch:
            raise AlarmCursorExpired(self._oldest_alarm_cursor())
        self._alarm_validate_sequence(sequence)
        return sequence

    def _alarm_validate_sequence(self, sequence: int) -> None:
        if sequence > self._alarm_sequence:
            raise ValueError("Alarm cursor is ahead of the feed")
        if self._alarm_feed and sequence < self._alarm_feed[0][0] - 1:
            raise AlarmCursorExpired(self._oldest_alarm_cursor())

    def _alarms_after(self, sequence: int, device_id: str, limit: int = 500):
        return [
            (item_sequence, alarm)
            for item_sequence, alarm in self._alarm_feed
            if item_sequence > sequence and (not device_id or alarm.device_id == device_id)
        ][:limit]

    def _make_alarm_cursor(self, sequence: int) -> str:
        return f"{self._alarm_epoch}-{sequence}"

    def _oldest_alarm_cursor(self) -> str:
        sequence = self._alarm_feed[0][0] - 1 if self._alarm_feed else self._alarm_sequence
        return self._make_alarm_cursor(sequence)

    def list_media(self, media_filter: MediaFilter | None = None):
        with self._storage_lock:
            return self._storage_required().list(media_filter or MediaFilter())

    def get_media(self, media_id: str):
        with self._storage_lock:
            return self._storage_required().get(media_id)

    def get_storage_quotas(self) -> tuple[MediaQuota, MediaQuota]:
        with self._storage_lock:
            config = self._storage_required().config
            return replace(config.snapshot), replace(config.record)

    def set_storage_quotas(self, snapshot: MediaQuota, record: MediaQuota) -> None:
        snapshot, record = replace(snapshot), replace(record)
        if any(type(value) is not int or value <= 0 for value in (
            snapshot.retention_days, snapshot.max_bytes, record.retention_days, record.max_bytes,
        )):
            raise ValueError("Positive integer media limits are required")
        with self._lock:
            with self._storage_lock:
                storage = self._storage_required()
                storage.config = replace(storage.config, snapshot=snapshot, record=record)
                self._config.storage = replace(self._config.storage, snapshot=snapshot, record=record)

    def get_media_queue_stats(self) -> dict[str, int]:
        with self._lock:
            return {"pending": len(self._media_queue), "peak_pending": self._media_peak,
                    "dropped": self._media_dropped}

    def poll_events(self, timeout_ms: int = 0) -> list[Event]:
        if timeout_ms < 0:
            raise ValueError("Negative event timeout")
        with self._event_changed:
            if timeout_ms and not self._events:
                self._event_changed.wait_for(
                    lambda: self._mqtt is None or bool(self._events),
                    timeout_ms / 1000,
                )
            events: list[Event] = []
            if self._dropped_events:
                events.append(Event(EventKind.error, detail="Event buffer overflow"))
                self._dropped_events = False
            events.extend(self._events)
            self._events.clear()
            return events

    def _storage_required(self) -> Storage:
        if self._storage is None:
            raise RuntimeError("Start the SDK before querying media")
        return self._storage

    def _emit(self, event: Event) -> None:
        if len(self._events) == 1024:
            self._events.popleft()
            self._dropped_events = True
        self._events.append(event)
        self._event_changed.notify_all()

    def _write_media(self, storage: Storage) -> None:
        next_run = time.monotonic() + 1
        while True:
            with self._media_changed:
                self._media_changed.wait_for(lambda: self._writer_stopping or self._media_queue,
                                             timeout=max(0, next_run - time.monotonic()))
                if self._writer_stopping and not self._media_queue:
                    return
                item = None
                if time.monotonic() >= next_run:
                    next_run = time.monotonic() + 1
                    now = _now_ms()
                    maintenance_time = self._media_queue[0][3] if self._media_queue else now
                    for mid, (request_id, deadline) in list(self._publishing.items()):
                        if deadline and deadline <= now:
                            self._update_wake(request_id, WakeState.delivery_unknown, "PUBACK deadline elapsed")
                            self._publishing.pop(mid, None)
                elif self._media_queue:
                    item = self._media_queue.popleft()
                    self._media_bytes -= len(item[2])
                else:
                    continue
            try:
                with self._storage_lock:
                    if item is None:
                        storage.maintain(maintenance_time)
                        continue
                    media = storage.ingest(*item)
                if media is not None:
                    with self._lock:
                        self._emit(Event(EventKind.media_ready, media.device_id, media.id, media.kind.name))
            except Exception as error:
                with self._lock:
                    self._emit(Event(EventKind.error, item[0] if item else "", detail=str(error)))

    def _on_connect(self, client, userdata, flags, reason_code, properties) -> None:
        with self._lock:
            if _reason_failed(reason_code):
                self._emit(Event(EventKind.error, detail=_reason_text(reason_code)))
                return
            self._subscription_failed = False
            self._pending_subscriptions.clear()
            subscriptions = set(self._routes)
            if self._config.discovery_topic:
                subscriptions.add(self._config.discovery_topic)
            if self._application_request:
                subscriptions.add(self._application_request)
            for topic in sorted(subscriptions):
                result, mid = client.subscribe(topic, qos=1)
                if result != mqtt.MQTT_ERR_SUCCESS:
                    self._subscription_failed = True
                    self._emit(Event(EventKind.error, id=topic, detail=mqtt.error_string(result)))
                else:
                    self._pending_subscriptions.add(mid)
            if not self._pending_subscriptions and not self._subscription_failed:
                self._ready = True
                self._emit(Event(EventKind.connected))

    def _on_connect_fail(self, client, userdata) -> None:
        with self._lock:
            if not self._stopping:
                self._ready = False
                self._emit(Event(EventKind.error, detail="MQTT connection failed"))
                self._emit(Event(EventKind.disconnected, detail="MQTT connection failed"))

    def _on_disconnect(
        self,
        client,
        userdata,
        disconnect_flags,
        reason_code,
        properties,
    ) -> None:
        with self._lock:
            was_ready = self._ready
            self._ready = False
            self._pending_subscriptions.clear()
            for _, event, _ in self._pending_cgi.values():
                event.set()
            for event, _ in self._cgi_inflight.values():
                event.set()
            for mid, (request_id, _) in list(self._publishing.items()):
                self._update_wake(
                    request_id,
                    WakeState.delivery_unknown,
                    "MQTT connection ended before PUBACK",
                )
                self._publishing.pop(mid, None)
            if was_ready or self._stopping:
                detail = "" if self._stopping else _reason_text(reason_code)
                self._emit(Event(EventKind.disconnected, detail=detail))

    def _on_subscribe(self, client, userdata, mid, reason_code_list, properties) -> None:
        with self._lock:
            if mid not in self._pending_subscriptions:
                return
            self._pending_subscriptions.remove(mid)
            if len(reason_code_list) != 1 or any(_reason_failed(code) for code in reason_code_list):
                self._subscription_failed = True
                self._emit(Event(EventKind.error, detail="MQTT subscription rejected"))
            if not self._pending_subscriptions and not self._subscription_failed:
                self._ready = True
                self._emit(Event(EventKind.connected))

    def _on_publish(self, client, userdata, mid, reason_code, properties) -> None:
        with self._lock:
            item = self._publishing.pop(mid, None)
            if item is None:
                return
            request_id, _ = item
            if _reason_failed(reason_code):
                self._update_wake(request_id, WakeState.failed, _reason_text(reason_code))
            else:
                self._update_wake(request_id, WakeState.broker_acknowledged, "")

    def _on_message(self, client, userdata, message) -> None:
        upload_task = None
        with self._lock:
            topic = message.topic
            payload = bytes(message.payload)
            if not payload:
                return
            if topic == self._application_request:
                if not message.retain:
                    self._on_application_request(payload)
                return

            route = self._routes.get(topic)
            received_at = _now_ms()
            device_id = ""
            try:
                value = None
                if payload.lstrip(b" \r\n\t").startswith(b"{"):
                    try:
                        value = json.loads(payload)
                    except (json.JSONDecodeError, UnicodeDecodeError):
                        value = None
                alarm_prefix = ""
                if route is not None:
                    kind, indexes = route
                    if kind == "cgi_downlink":
                        if self._http_upload_active() and self._config.http_upload.mode == MediaPushMode.adaptive:
                            self._on_cgi_downlink(topic, value)
                        return
                    device = self._identify(indexes, value)
                    alarm_prefix = self._device_alarm_prefixes.get(device.id, "")
                else:
                    if not self._config.discovery_topic or topic in {
                        self._application_result,
                        "/api/v1/uplink",
                        "/api/v1/downlink",
                    }:
                        return
                    if not mqtt.topic_matches_sub(self._config.discovery_topic, topic):
                        return
                    if topic.endswith("/api/v1/downlink"):
                        if self._http_upload_active() and self._config.http_upload.mode == MediaPushMode.adaptive:
                            self._on_cgi_downlink(topic, value)
                        return
                    if topic.endswith("/api/v1/uplink"):
                        return
                    suffix = topic.rsplit("/", 1)[-1]
                    if suffix == "message":
                        return
                    if suffix == "result":
                        if "/" not in topic or not self._http_upload_active():
                            return
                        root = topic.rsplit("/", 1)[0]
                        idx = self._discovered_routes.get(root)
                        if idx is not None:
                            self._on_upload_result(self._devices[idx], value)
                        return
                    kind = {
                        "status": "status",
                        "snapshot": "snapshot",
                        "record": "record",
                    }.get(suffix, "alarm")
                    root = topic if kind == "alarm" else topic.rsplit("/", 1)[0] if "/" in topic else ""
                    if not root:
                        return
                    device = self._discovered_device(kind, root, value, received_at)
                    if device is None:
                        return
                    alarm_prefix = root

                device_id = device.id
                if kind == "upload_result":
                    self._on_upload_result(device, value)
                    return
                if kind in {"snapshot", "record"}:
                    if len(self._media_queue) >= 4096 or self._media_bytes + len(payload) > (256 << 20):
                        self._media_dropped += 1
                        if self._media_dropped == 1:
                            self._emit(Event(EventKind.error, device.id, detail="Media queue full; incoming chunk dropped"))
                        return
                    self._media_queue.append((
                        device.id,
                        MediaKind.snapshot if kind == "snapshot" else MediaKind.record,
                        payload,
                        received_at,
                    ))
                    self._media_bytes += len(payload)
                    self._media_peak = max(self._media_peak, len(self._media_queue))
                    self._touch_device(device, received_at)
                    self._media_changed.notify()
                    return

                if not isinstance(value, dict):
                    raise RuntimeError("Invalid SC411 JSON message")
                if kind == "status":
                    self._touch_device(device, received_at)
                    self._statuses[device.id] = DeviceStatus(device.id, received_at, payload.decode("utf-8"))
                    self._emit(Event(EventKind.status, device.id))
                    return
                event_id = value.get("event_id")
                if not isinstance(event_id, str) or not event_id:
                    raise RuntimeError("SC411 alarm has no event_id")
                self._touch_device(device, received_at)
                event_type = value.get("event_type") if isinstance(value.get("event_type"), str) else ""
                alarm = Alarm(
                    device.id,
                    event_id,
                    event_type,
                    received_at,
                    payload.decode("utf-8"),
                )
                key = (device.id, alarm.event_id)
                if key not in self._alarms:
                    self._alarms[key] = alarm
                    while len(self._alarms) > 4096:
                        self._alarms.pop(next(iter(self._alarms)))
                    self._alarm_sequence += 1
                    self._alarm_feed.append((self._alarm_sequence, alarm))
                    if len(self._alarm_feed) > _ALARM_FEED_SIZE:
                        self._alarm_feed.popleft()
                    self._emit(Event(EventKind.alarm, device.id, alarm.event_id))
                if self._http_upload_active() and alarm_prefix and self._upload_executor is not None:
                    media_items = _extract_alarm_media(value, event_id)
                    if media_items:
                        if self._upload_pending >= _MAX_UPLOAD_QUEUE:
                            self._upload_dropped += 1
                            if self._upload_dropped == 1:
                                self._emit(Event(
                                    EventKind.error, device.id, event_id,
                                    "HTTP upload queue full; alarm upload dropped",
                                ))
                        else:
                            self._upload_pending += 1
                            raw_mac = value.get("mac_address") if isinstance(value.get("mac_address"), str) else ""
                            if not raw_mac and isinstance(value.get("mac"), str):
                                raw_mac = value["mac"]
                            upload_task = (
                                self._upload_executor,
                                device.id,
                                device.mac,
                                raw_mac,
                                alarm_prefix,
                                event_id,
                                event_type,
                                media_items,
                            )
            except Exception as error:
                self._emit(Event(EventKind.error, device_id, detail=str(error)))
        if upload_task is not None:
            executor = upload_task[0]
            try:
                executor.submit(self._process_upload_task, *upload_task[1:])
            except RuntimeError:
                with self._lock:
                    self._upload_pending = max(0, self._upload_pending - 1)

    def _identity(self, value, status: bool) -> tuple[str, str]:
        if not isinstance(value, dict):
            return "", ""
        mac = value.get("mac" if status else "mac_address")
        if not isinstance(mac, str) or not mac:
            mac = value.get("mac_address" if status else "mac")
        serial = value.get("sn")
        if not isinstance(serial, str) or not serial:
            serial = value.get("serial_number")
        return _normalize_mac(mac) if isinstance(mac, str) else "", serial if isinstance(serial, str) else ""

    def _identify(self, indexes: list[int], value) -> Device:
        matches = []
        for index in indexes:
            device = self._devices[index]
            if isinstance(value, dict):
                raw_mac = value.get("mac")
                if not isinstance(raw_mac, str) or not raw_mac:
                    raw_mac = value.get("mac_address")
                raw_serial = value.get("sn")
                if not isinstance(raw_serial, str) or not raw_serial:
                    raw_serial = value.get("serial_number")
                if isinstance(raw_mac, str) and raw_mac and _normalize_mac(raw_mac) != device.mac:
                    continue
                if isinstance(raw_serial, str) and raw_serial and device.serial_number and raw_serial != device.serial_number:
                    continue
            matches.append(device)
        if len(matches) > 1:
            raise RuntimeError("Ambiguous SC411 identity on shared topic")
        if not matches:
            raise RuntimeError("SC411 identity does not match configured topic")
        return matches[0]

    def _discovered_device(self, kind: str, root: str, value, received_at: int) -> Device | None:
        mac, serial = self._identity(value, status=(kind == "status"))
        identity_message = kind in {"status", "alarm"}
        index = self._discovered_routes.get(root)
        if index is not None:
            current = self._devices[index]
            if (
                (mac and mac != current.mac)
                or (serial and current.serial_number and serial != current.serial_number)
            ):
                if mac and mac != current.mac:
                    self._conflicting_routes.add(root)
                raise RuntimeError("Conflicting SC411 identity on discovered topic")
            if not identity_message and not mac and root in self._conflicting_routes:
                raise RuntimeError("Cannot attribute SC411 media on a shared topic")
            if identity_message and not mac:
                return None
            if not current.serial_number and serial:
                if any(
                    other.mac != current.mac and other.serial_number == serial
                    for other in self._devices
                ):
                    raise RuntimeError("Conflicting SC411 serial number")
                current = replace(current, serial_number=serial)
                self._devices[index] = current
            return current

        if not identity_message or not mac:
            return None
        if kind == "alarm" and (
            not isinstance(value, dict)
            or not isinstance(value.get("event_id"), str)
            or not value.get("event_id")
            or not isinstance(value.get("event_type"), str)
            or not value.get("event_type")
        ):
            return None
        if any(
            existing.mac == mac
            or _path_key(existing.id) == mac
            or (serial and existing.serial_number == serial)
            for existing in self._devices
        ):
            raise RuntimeError("SC411 identity is already bound to another topic")
        if len(self._devices) >= 512:
            raise RuntimeError("Discovered device limit reached")

        device = Device(mac, serial, mac, received_at)
        self._discovered_routes[root] = len(self._devices)
        self._device_alarm_prefixes[mac] = root
        if self._config.discovery_wake_prefix:
            topic = self._config.discovery_wake_prefix + "/wake/" + mac
            _validate_publish_topic(topic)
            self._wake_topics[mac] = topic
        self._devices.append(device)
        self._emit(Event(EventKind.device_discovered, mac))
        return device

    def _resolve_advertise_host(self, device_id: str) -> str:
        if self._config.http_upload.advertise_host:
            return self._config.http_upload.advertise_host
        if self._config.http_upload.bind_host and self._config.http_upload.bind_host != "0.0.0.0":
            return self._config.http_upload.bind_host
        with self._lock:
            status = self._statuses.get(device_id)
        if status is not None:
            camera_ip = _extract_camera_ip(status.json)
            if camera_ip:
                probed = PutListener.probe_local_ipv4(camera_ip, 80)
                if probed:
                    return probed
        return PutListener.probe_local_ipv4(self._config.broker.host, self._config.broker.port)

    def _on_cgi_downlink(self, topic: str, value) -> None:
        if not isinstance(value, dict):
            return
        msg_id = value.get("msgId")
        if not isinstance(msg_id, str) or not msg_id:
            return
        entry = self._pending_cgi.get(msg_id)
        if entry is None or entry[0] != topic:
            return
        _, event, holder = entry
        if event.is_set():
            return
        holder.append(json.dumps(value, separators=(",", ":")))
        event.set()

    def _on_upload_result(self, device: Device, value) -> None:
        if not self._http_upload_active() or not isinstance(value, dict):
            return
        if value.get("type") != "alarmUploadResult":
            return
        event_id = value.get("event_id")
        if not isinstance(event_id, str) or not event_id:
            return
        raw_mac = value.get("mac_address")
        if isinstance(raw_mac, str) and raw_mac and _normalize_mac(raw_mac) != device.mac:
            return

        now = time.monotonic()

        def handle_item(item, kind: MediaKind) -> None:
            if not isinstance(item, dict):
                return
            idx = item.get("index")
            if isinstance(idx, bool) or not isinstance(idx, int) or idx < 0:
                return
            filename = item.get("filename") if isinstance(item.get("filename"), str) else ""
            result = item.get("result") if isinstance(item.get("result"), str) else ""
            reason = item.get("reason") if isinstance(item.get("reason"), str) else ""
            key = (device.id, event_id, kind, idx)
            target = self._upload_targets.get(key)
            if target is None or target[1] <= now or (filename and target[0] != filename):
                return
            ok = result == "success"
            if not ok and not target[3]:
                token = str(target[2])
                self._upload_targets.pop(key, None)
                self._put_listener.cancel(token)
            if not ok:
                detail = f"SC411 S3 upload failed ({kind.name}[{idx}]): {reason or result}"
                self._emit(Event(EventKind.error, device.id, event_id, detail))

        snapshots = value.get("snapshot")
        if isinstance(snapshots, list):
            for item in snapshots:
                handle_item(item, MediaKind.snapshot)
        video = value.get("video_clip")
        if isinstance(video, dict):
            handle_item(video, MediaKind.record)

    def _filter_needed_media(
        self,
        device_id: str,
        event_id: str,
        items: list[tuple[MediaKind, int, str]],
    ) -> list[tuple[MediaKind, int, str]]:
        candidates = []
        with self._storage_lock:
            if self._storage is None:
                return []
            for kind, idx, source_name in items:
                if not self._storage.has_media(device_id, kind, event_id, source_name):
                    candidates.append((kind, idx, source_name))
        if not candidates:
            return []
        now = time.monotonic()
        needed = []
        with self._lock:
            expired = [k for k, v in self._upload_targets.items() if v[1] <= now]
            for k in expired:
                self._upload_targets.pop(k, None)
            for kind, idx, source_name in candidates:
                if (device_id, event_id, kind, idx) not in self._upload_targets:
                    needed.append((kind, idx, source_name))
        return needed

    def _probe_adaptive_upload_enabled(
        self,
        device_id: str,
        device_mac: str,
        raw_mac: str,
        alarm_prefix: str,
        event_type: str,
    ) -> bool:
        event_num = _action_number(event_type)
        if event_num == 0:
            return False
        expected_downlink = alarm_prefix + "/api/v1/downlink"
        inflight_key = (device_id, event_num)
        is_initiator = False
        msg_id = ""
        mqtt_client = None
        with self._lock:
            if self._stopping or not self._ready or self._mqtt is None:
                return False
            inflight = self._cgi_inflight.get(inflight_key)
            if inflight is not None:
                wait_event, holder = inflight
            else:
                if self._cgi_timeout_until.get(device_id, 0.0) > time.monotonic():
                    return False
                msg_id = "sc411-" + secrets.token_hex(12)
                wait_event = threading.Event()
                holder = []
                self._pending_cgi[msg_id] = (expected_downlink, wait_event, holder)
                self._cgi_inflight[inflight_key] = (wait_event, holder)
                mqtt_client = self._mqtt
                is_initiator = True

        try:
            if is_initiator and mqtt_client is not None:
                request_payload = json.dumps(
                    {
                        "msgId": msg_id,
                        "mac": raw_mac or device_mac,
                        "method": "POST",
                        "uri": "/cgi-bin/operator/operator.cgi?action=get.event.alarm.action&format=json",
                        "data": {"eventType": event_num},
                    },
                    separators=(",", ":"),
                )
                info = mqtt_client.publish(alarm_prefix + "/api/v1/uplink", request_payload, qos=1, retain=False)
                if info.rc != mqtt.MQTT_ERR_SUCCESS:
                    wait_event.set()
                    return False
            wait_event.wait(self._config.http_upload.cgi_timeout_ms / 1000.0)
        finally:
            if is_initiator:
                wait_event.set()
                with self._lock:
                    self._pending_cgi.pop(msg_id, None)
                    if self._cgi_inflight.get(inflight_key) == (wait_event, holder):
                        self._cgi_inflight.pop(inflight_key, None)
                    if holder:
                        self._cgi_timeout_until.pop(device_id, None)
                    elif not self._stopping and self._ready:
                        now_mono = time.monotonic()
                        expired_cd = [
                            dev for dev, ts in self._cgi_timeout_until.items() if ts <= now_mono
                        ]
                        for dev in expired_cd:
                            self._cgi_timeout_until.pop(dev, None)
                        self._cgi_timeout_until[device_id] = now_mono + 5.0
        if not holder or self._stopping or not self._ready:
            return False
        try:
            reply = json.loads(holder[0])
        except (json.JSONDecodeError, ValueError):
            return False
        if not isinstance(reply, dict):
            return False
        reply_data = reply.get("data")
        push = reply_data.get("pushAction") if isinstance(reply_data, dict) else None
        return (
            reply.get("status") == 200
            and _normalize_mac(reply.get("mac", "")) == device_mac
            and isinstance(reply_data, dict)
            and reply_data.get("eventType") == event_num
            and isinstance(push, dict)
            and push.get("filePushMethod") == 1
            and push.get("enable") == 1
        )

    def _cancel_reserved_targets(self, reserved: list[tuple[tuple[str, str, MediaKind, int], str]]) -> None:
        for _, token in reserved:
            self._put_listener.cancel(token)
        with self._lock:
            for key, _ in reserved:
                target = self._upload_targets.get(key)
                if target is not None and not target[3]:
                    self._upload_targets.pop(key, None)

    def _reserve_and_publish_upload(
        self,
        device_id: str,
        device_mac: str,
        raw_mac: str,
        alarm_prefix: str,
        event_id: str,
        event_type: str,
        needed: list[tuple[MediaKind, int, str]],
    ) -> None:
        host = self._resolve_advertise_host(device_id)
        port = self._config.http_upload.advertise_port or self._put_listener.port
        if not host or port == 0:
            with self._lock:
                self._emit(Event(EventKind.error, device_id, event_id,
                                 "HTTP upload advertise address is unavailable"))
            return

        with self._storage_lock:
            if self._storage is None:
                return
            incoming = self._storage.incoming_dir

        expires = time.monotonic() + self._config.http_upload.request_ttl_ms / 1000.0
        scheme = self._config.http_upload.advertise_scheme.lower()
        message: dict[str, object] = {
            "type": "alarmUpload",
            "event_id": event_id,
            "event_type": event_type,
            "mac_address": raw_mac or device_mac,
        }
        snapshots_out = []
        reserved: list[tuple[tuple[str, str, MediaKind, int], str]] = []

        try:
            for kind, idx, source_name in needed:
                token = secrets.token_hex(16) + _sanitize_token_extension(source_name, kind)
                url = f"{scheme}://{host}:{port}/sc411-put/{token}"
                key = (device_id, event_id, kind, idx)

                def make_commit(c_kind=kind, c_name=source_name, c_key=key):
                    def commit(part_path, size_bytes: int, digest_hex: str) -> bool:
                        try:
                            with self._storage_lock:
                                if self._storage is None:
                                    return False
                                saved = self._storage.ingest_file(
                                    device_id, c_kind, event_id, c_name,
                                    part_path, size_bytes, _now_ms(), digest_hex,
                                )
                            with self._lock:
                                target = self._upload_targets.get(c_key)
                                if target is not None:
                                    target[3] = True
                                if saved is not None:
                                    self._emit(Event(
                                        EventKind.media_ready, saved.device_id,
                                        saved.id, saved.kind.name,
                                    ))
                            return True
                        except Exception as error:
                            with self._lock:
                                self._emit(Event(EventKind.error, device_id, event_id, str(error)))
                            return False
                    return commit

                if not self._put_listener.reserve(
                    token, incoming, self._config.storage.max_media_bytes, expires, make_commit(),
                ):
                    continue
                abort_all = False
                duplicate_key = False
                with self._lock:
                    if self._stopping:
                        abort_all = True
                    else:
                        now_check = time.monotonic()
                        expired_targets = [
                            k for k, v in self._upload_targets.items() if v[1] <= now_check
                        ]
                        for k in expired_targets:
                            self._upload_targets.pop(k, None)
                        if len(self._upload_targets) >= _MAX_UPLOAD_TARGETS:
                            abort_all = True
                            self._emit(Event(
                                EventKind.error, device_id, event_id,
                                "HTTP upload target limit reached; alarm upload skipped",
                            ))
                        elif key in self._upload_targets:
                            duplicate_key = True
                        else:
                            self._upload_targets[key] = [url, expires, token, False]
                if abort_all:
                    self._put_listener.cancel(token)
                    self._cancel_reserved_targets(reserved)
                    return
                if duplicate_key:
                    self._put_listener.cancel(token)
                    continue
                reserved.append((key, token))
                entry = {"index": idx, "method": "PUT", "filename": url}
                if kind is MediaKind.record:
                    message["video_clip"] = entry
                else:
                    snapshots_out.append(entry)

            if not reserved:
                return
            if snapshots_out:
                message["snapshot"] = snapshots_out

            with self._lock:
                mqtt_client = None if (self._stopping or not self._ready) else self._mqtt
            if mqtt_client is None:
                self._cancel_reserved_targets(reserved)
                return

            payload = json.dumps(message, separators=(",", ":"))
            info = mqtt_client.publish(alarm_prefix + "/message", payload, qos=1, retain=False)
            if info.rc != mqtt.MQTT_ERR_SUCCESS:
                self._cancel_reserved_targets(reserved)
                with self._lock:
                    self._emit(Event(EventKind.error, device_id, event_id, mqtt.error_string(info.rc)))
        except Exception:
            self._cancel_reserved_targets(reserved)
            raise

    def _process_upload_task(
        self,
        device_id: str,
        device_mac: str,
        raw_mac: str,
        alarm_prefix: str,
        event_id: str,
        event_type: str,
        items: list[tuple[MediaKind, int, str]],
    ) -> None:
        try:
            if not self._filter_needed_media(device_id, event_id, items):
                return
            if (
                self._config.http_upload.mode == MediaPushMode.adaptive
                and not self._probe_adaptive_upload_enabled(
                    device_id, device_mac, raw_mac, alarm_prefix, event_type,
                )
            ):
                return
            needed = self._filter_needed_media(device_id, event_id, items)
            if needed:
                self._reserve_and_publish_upload(
                    device_id, device_mac, raw_mac, alarm_prefix, event_id, event_type, needed,
                )
        except Exception as error:
            with self._lock:
                self._emit(Event(EventKind.error, device_id, event_id, str(error)))
        finally:
            with self._lock:
                self._upload_pending = max(0, self._upload_pending - 1)

    def _touch_device(self, device: Device, timestamp: int) -> None:
        index = next(index for index, current in enumerate(self._devices) if current.id == device.id)
        if self._devices[index].last_seen_at_ms != timestamp:
            self._devices[index] = replace(self._devices[index], last_seen_at_ms=timestamp)

    def _submit_wake(self, device_id: str, request_id: str, expires_at_ms: int) -> WakeRequest:
        if not isinstance(request_id, str) or not request_id:
            raise ValueError("request_id must be a non-empty string")
        if not any(device.id == device_id for device in self._devices):
            raise ValueError("Invalid request or device ID")
        if (
            isinstance(expires_at_ms, bool)
            or not isinstance(expires_at_ms, int)
            or expires_at_ms < 0
            or expires_at_ms > 9_223_372_036_854_775_807
        ):
            raise ValueError("Invalid wake expiry")

        existing = self._requests.get(request_id)
        if existing:
            if existing.device_id != device_id:
                raise ValueError("Request ID belongs to another device")
            return existing

        request = WakeRequest(request_id, device_id, WakeState.accepted, _now_ms(), "")
        self._requests[request_id] = request
        if len(self._requests) > 4096:
            in_flight = self._application_pending | {rid for rid, _ in self._publishing.values()}
            for old_id in list(self._requests):
                if len(self._requests) <= 4096:
                    break
                if old_id not in in_flight:
                    self._requests.pop(old_id, None)
        topic = self._wake_topics.get(device_id)
        if expires_at_ms and expires_at_ms <= request.updated_at_ms:
            self._update_wake(request_id, WakeState.expired, "Wake request expired")
        elif topic is None:
            self._update_wake(request_id, WakeState.failed, "Native wake route is not configured")
        elif not self._ready or self._mqtt is None:
            self._update_wake(request_id, WakeState.failed, "MQTT connection is not ready")
        else:
            info = self._mqtt.publish(topic, payload=b"wake", qos=1, retain=False)
            if info.rc != mqtt.MQTT_ERR_SUCCESS:
                self._update_wake(request_id, WakeState.failed, mqtt.error_string(info.rc))
            else:
                self._publishing[info.mid] = (request_id, expires_at_ms)
                self._emit(Event(EventKind.wake, device_id, request_id))
        return self._requests[request_id]

    def _update_wake(self, request_id: str, state: WakeState, error: str) -> None:
        previous = self._requests[request_id]
        updated = replace(previous, state=state, updated_at_ms=_now_ms(), error=error)
        self._requests[request_id] = updated
        self._emit(Event(EventKind.wake, updated.device_id, request_id, error))
        if request_id in self._application_pending and self._ready:
            self._application_pending.remove(request_id)
            self._publish_application_result(updated)

    def _publish_application_result(self, request: WakeRequest) -> None:
        if self._mqtt is None or not self._application_result:
            return
        payload = json.dumps(
            {
                "device_id": request.device_id,
                "request_id": request.request_id,
                "state": request.state.name,
                "updated_at_ms": request.updated_at_ms,
                "error": request.error,
            },
            separators=(",", ":"),
        )
        info = self._mqtt.publish(self._application_result, payload, qos=1, retain=False)
        if info.rc != mqtt.MQTT_ERR_SUCCESS:
            self._emit(Event(EventKind.error, request.device_id, request.request_id,
                             mqtt.error_string(info.rc)))

    def _on_application_request(self, payload: bytes) -> None:
        try:
            value = json.loads(payload)
            if not isinstance(value, dict):
                raise ValueError("Wake request must be a JSON object")
            request_id = value.get("request_id")
            device_id = value.get("device_id")
            if not isinstance(request_id, str) or not isinstance(device_id, str):
                raise ValueError("Wake request requires string device_id and request_id")
            expires_at_ms = value.get("expires_at_ms", 0)
            if (
                isinstance(expires_at_ms, bool)
                or not isinstance(expires_at_ms, int)
                or expires_at_ms < 0
                or expires_at_ms > 9_007_199_254_740_991
            ):
                raise ValueError("Invalid application wake deadline")
            request = self._submit_wake(device_id, request_id, expires_at_ms)
            if request.state == WakeState.accepted:
                self._application_pending.add(request_id)
            self._publish_application_result(request)
        except Exception as error:
            try:
                value = json.loads(payload)
            except (json.JSONDecodeError, UnicodeDecodeError):
                value = {}
            device = value.get("device_id", "") if isinstance(value, dict) else ""
            request_id = value.get("request_id", "") if isinstance(value, dict) else ""
            self._publish_application_result(
                WakeRequest(
                    request_id if isinstance(request_id, str) else "",
                    device if isinstance(device, str) else "",
                    WakeState.failed,
                    _now_ms(),
                    str(error),
                )
            )
