"""Data types for the native SC411 MQTT SDK."""

from dataclasses import dataclass, field
from enum import Enum
from pathlib import Path


class DeviceIdSource(Enum):
    serial_number = 0
    mac = 1


class MediaKind(Enum):
    snapshot = 0
    record = 1


class MediaPushMode(Enum):
    adaptive = 0
    general = 1
    aws_s3 = 2


class WakeState(Enum):
    accepted = 0
    broker_acknowledged = 1
    failed = 2
    expired = 3
    delivery_unknown = 4


class EventKind(Enum):
    connected = 0
    disconnected = 1
    status = 2
    alarm = 3
    wake = 4
    media_ready = 5
    error = 6
    device_discovered = 7


@dataclass
class BrokerConfig:
    host: str = ""
    port: int = 1883
    client_id: str = ""
    username: str = ""
    password: str = field(default="", repr=False)
    ca_file: str | Path = ""


@dataclass
class DeviceConfig:
    serial_number: str = ""
    mac: str = ""
    id_source: DeviceIdSource = DeviceIdSource.mac
    alarm_prefix: str = ""
    wake_prefix: str = ""


@dataclass
class MediaQuota:
    retention_days: int = 0
    max_bytes: int = 0


@dataclass
class StorageConfig:
    root_dir: str | Path = ""
    snapshot: MediaQuota = field(default_factory=MediaQuota)
    record: MediaQuota = field(default_factory=MediaQuota)
    min_free_bytes: int = 0
    max_media_bytes: int = 0
    assembly_timeout_ms: int = 0


@dataclass
class HttpUploadConfig:
    enabled: bool = True
    mode: MediaPushMode = MediaPushMode.adaptive
    bind_host: str = "0.0.0.0"
    port: int = 0
    advertise_host: str = ""
    advertise_port: int = 0
    advertise_scheme: str = "http"
    request_ttl_ms: int = 300_000
    cgi_timeout_ms: int = 2_500
    tls_cert_file: str | Path = ""
    tls_key_file: str | Path = ""


@dataclass
class Config:
    broker: BrokerConfig = field(default_factory=BrokerConfig)
    devices: list[DeviceConfig] = field(default_factory=list)
    storage: StorageConfig = field(default_factory=StorageConfig)
    discovery_topic: str = ""
    discovery_wake_prefix: str = "SC411SensingCam"
    application_topic: str = ""
    http_upload: HttpUploadConfig = field(default_factory=HttpUploadConfig)


@dataclass(frozen=True)
class Device:
    id: str
    serial_number: str
    mac: str
    last_seen_at_ms: int = 0


@dataclass(frozen=True)
class DeviceStatus:
    device_id: str
    received_at_ms: int
    json: str


@dataclass(frozen=True)
class Alarm:
    device_id: str
    event_id: str
    event_type: str
    received_at_ms: int
    json: str


@dataclass(frozen=True)
class AlarmPage:
    events: list[Alarm]
    next_cursor: str


@dataclass(frozen=True)
class WakeRequest:
    request_id: str
    device_id: str
    state: WakeState = WakeState.accepted
    updated_at_ms: int = 0
    error: str = ""


@dataclass(frozen=True)
class Media:
    id: str
    device_id: str
    event_id: str
    kind: MediaKind
    relative_path: Path
    source_name: str
    size_bytes: int
    received_at_ms: int


@dataclass
class MediaFilter:
    device_id: str = ""
    kind: MediaKind | None = None
    from_ms: int | None = None
    until_ms: int | None = None
    limit: int = 100
    offset: int = 0


@dataclass(frozen=True)
class Event:
    kind: EventKind
    device_id: str = ""
    id: str = ""
    detail: str = ""
