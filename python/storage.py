from __future__ import annotations

import base64
import binascii
import hashlib
import json
import os
import re
import shutil
import sqlite3
import struct
import threading
from datetime import datetime, timezone
from pathlib import Path
from typing import BinaryIO

from .models import Media, MediaFilter, MediaKind, StorageConfig


def _kind_name(kind: MediaKind) -> str:
    return kind.name


def _fnv1a(text: str) -> str:
    value = 1469598103934665603
    for byte in text.encode("utf-8"):
        value = ((value ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return format(value, "x")


def _read_uint(text: str) -> int | None:
    if not text or not text.isascii() or not text.isdecimal():
        return None
    return int(text)


def _string(value: object) -> str:
    return value if isinstance(value, str) else ""


class _Chunk:
    def __init__(self, event_id: str, name: str, content_type: str, digest: str,
                 start: int, end: int, total: int, data: bytes, complete: bool = False):
        self.event_id = event_id
        self.name = name
        self.content_type = content_type
        self.digest = digest
        self.start = start
        self.end = end
        self.total = total
        self.data = data
        self.complete = complete


def _parse(payload: bytes) -> _Chunk:
    if len(payload) >= 6:
        header_length = struct.unpack(">I", payload[:4])[0]
        if header_length == 0 or header_length > len(payload) - 4:
            header_length = struct.unpack("<I", payload[:4])[0]
        if 0 < header_length <= len(payload) - 4:
            header_bytes = payload[4:4 + header_length].split(b"\0", 1)[0]
            try:
                header = json.loads(header_bytes.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError):
                header = None
            if isinstance(header, dict):
                range_value = _string(header.get("Content-Range"))
                match = re.fullmatch(r"([0-9]+)-([0-9]+)/([0-9]+)", range_value)
                if match:
                    start, end, total = map(int, match.groups())
                    data = payload[4 + header_length:]
                    if start <= end < total and end - start + 1 == len(data):
                        return _Chunk(_string(header.get("X-Event-ID")),
                                      _string(header.get("X-File-Name")),
                                      _string(header.get("Content-Type")),
                                      _string(header.get("X-File-MD5")).lower(),
                                      start, end, total, data)

    try:
        message = json.loads(payload.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise RuntimeError("malformed media payload") from error
    if not isinstance(message, dict):
        raise RuntimeError("malformed media payload")
    event_id = message.get("event_id")
    name = message.get("filename")
    encoded = message.get("base64")
    if not isinstance(event_id, str) or not isinstance(name, str) or not isinstance(encoded, str):
        raise RuntimeError("malformed media payload")
    if not event_id or not name:
        raise RuntimeError("malformed media payload")
    try:
        data = base64.b64decode(encoded, validate=True)
    except (binascii.Error, ValueError) as error:
        raise RuntimeError("malformed media payload") from error
    if not data:
        raise RuntimeError("malformed media payload")
    return _Chunk(event_id, name, "image/jpeg", "", 0, len(data) - 1,
                  len(data), data, True)


def _valid_digest(value: str) -> bool:
    return len(value) == 32 and all(character in "0123456789abcdefABCDEF" for character in value)


def _add_range(value: str, start: int, end: int) -> str:
    ranges = []
    if value:
        for item in value.split(","):
            dash = item.find("-")
            if dash < 0:
                continue
            a = _read_uint(item[:dash])
            b = _read_uint(item[dash + 1:])
            if a is not None and b is not None and a <= b:
                ranges.append((a, b))
    ranges.append((start, end))
    ranges.sort()
    merged: list[list[int]] = []
    for a, b in ranges:
        if not merged or a > merged[-1][1] + 1:
            merged.append([a, b])
        elif b > merged[-1][1]:
            merged[-1][1] = b
    return ",".join(f"{a}-{b}" for a, b in merged)


def _ranges_complete(value: str, total: int) -> bool:
    ranges = []
    if value:
        for item in value.split(","):
            dash = item.find("-")
            if dash < 0:
                return False
            start = _read_uint(item[:dash])
            end = _read_uint(item[dash + 1:])
            if start is None or end is None:
                return False
            ranges.append((start, end))
    ranges.sort()
    cursor = 0
    for start, end in ranges:
        if start > cursor:
            return False
        cursor = max(cursor, end + 1)
    return cursor == total


def _ranges_conflict(value: str, start: int, end: int, path: Path, data: bytes) -> bool:
    if not value or not path.exists():
        return False
    chunk_size = 64 * 1024
    view = memoryview(data)
    with path.open("rb") as existing:
        for item in value.split(","):
            dash = item.find("-")
            if dash < 0:
                continue
            old_start = _read_uint(item[:dash])
            old_end = _read_uint(item[dash + 1:])
            if old_start is None or old_end is None or old_end < start or end < old_start:
                continue
            overlap_start = max(start, old_start)
            overlap_end = min(end, old_end)
            existing.seek(overlap_start)
            offset = overlap_start
            remaining = overlap_end - overlap_start + 1
            while remaining > 0:
                size = min(remaining, chunk_size)
                old = existing.read(size)
                if len(old) != size or old != view[offset - start:offset - start + size]:
                    return True
                offset += size
                remaining -= size
    return False


def _extension(name: str, kind: MediaKind) -> str:
    suffix = Path(name).suffix.lower()
    if kind is MediaKind.snapshot:
        return suffix if suffix in {".jpg", ".jpeg", ".png"} else ".jpg"
    return suffix if suffix in {".mp4", ".mkv", ".avi", ".ts", ".mov"} else ".mp4"


def _relative_path(device_id: str, kind: MediaKind, media_id: str,
                   name: str, received_at_ms: int) -> Path:
    seconds = int(received_at_ms / 1000)
    timestamp = datetime.fromtimestamp(seconds, timezone.utc)
    return (Path(device_id) / timestamp.strftime("%Y") / timestamp.strftime("%m") /
            timestamp.strftime("%d") / timestamp.strftime("%H") / kind.name /
            f"{media_id}{_extension(name, kind)}")


def _media(row: sqlite3.Row) -> Media:
    return Media(row["id"], row["device_id"], row["event_id"],
                 MediaKind[row["kind"]], Path(row["relative_path"]),
                 row["source_name"], row["size_bytes"], row["received_at_ms"])


class Storage:
    """SQLite indexed media store matching the C++ SDK on-disk format."""

    def __init__(self, config: StorageConfig):
        self.config = config
        self.root = Path(config.root_dir).expanduser()
        if not self.root.is_absolute():
            raise ValueError("storage root must be absolute")
        limits = (config.snapshot.retention_days, config.snapshot.max_bytes,
                  config.record.retention_days, config.record.max_bytes,
                  config.max_media_bytes, config.assembly_timeout_ms)
        if any(value <= 0 for value in limits):
            raise ValueError("Positive media limits are required")
        self.root.mkdir(parents=True, exist_ok=True)
        self._mutex = threading.RLock()
        self._lock_file: BinaryIO | None = None
        self._connection: sqlite3.Connection | None = None
        try:
            self._acquire_lock()
            self._connection = sqlite3.connect(
                self.root / "index.sqlite3", check_same_thread=False, isolation_level=None
            )
            self._connection.row_factory = sqlite3.Row
            self._connection.execute("PRAGMA journal_mode=WAL")
            self._connection.executescript(
                """
                CREATE TABLE IF NOT EXISTS media(
                  id TEXT PRIMARY KEY,device_id TEXT,event_id TEXT,kind TEXT,
                  relative_path TEXT,source_name TEXT,size_bytes INTEGER,
                  received_at_ms INTEGER,md5 TEXT
                );
                CREATE INDEX IF NOT EXISTS media_order ON media(kind,received_at_ms,id);
                CREATE TABLE IF NOT EXISTS assemblies(
                  key TEXT PRIMARY KEY,device_id TEXT,event_id TEXT,kind TEXT,
                  source_name TEXT,content_type TEXT,md5 TEXT,total_bytes INTEGER,
                  received_at_ms INTEGER,temp_path TEXT,ranges TEXT
                );
                """
            )
            self._recover()
        except BaseException:
            self.close()
            raise

    def _acquire_lock(self) -> None:
        lock_path = self.root / ".sc411-media.lock"
        if os.name == "nt":
            import ctypes
            import msvcrt

            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
            create_file = kernel32.CreateFileW
            create_file.argtypes = (
                ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32,
                ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p
            )
            create_file.restype = ctypes.c_void_p
            handle = create_file(str(lock_path), 0xC0000000, 0, None, 4, 0x2, None)
            if handle in (None, ctypes.c_void_p(-1).value):
                raise RuntimeError("storage root is locked")
            descriptor = msvcrt.open_osfhandle(handle, os.O_RDWR | os.O_BINARY)
            self._lock_file = os.fdopen(descriptor, "r+b", buffering=0)
        else:
            self._lock_file = lock_path.open("a+b")
            import fcntl
            try:
                fcntl.flock(self._lock_file.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError as error:
                self._lock_file.close()
                self._lock_file = None
                raise RuntimeError("storage root is locked") from error

        self._lock_file.seek(0, os.SEEK_END)
        if self._lock_file.tell() == 0:
            self._lock_file.write(b"\0")
            self._lock_file.flush()

    def _db(self) -> sqlite3.Connection:
        if self._connection is None:
            raise RuntimeError("storage is closed")
        return self._connection

    def _path(self, relative: str | Path) -> Path:
        target = (self.root / relative).resolve()
        if not target.is_relative_to(self.root.resolve()):
            raise RuntimeError("storage index path escapes root")
        return target

    def _recover(self) -> None:
        connection = self._db()
        for assembly in connection.execute("SELECT * FROM assemblies").fetchall():
            temp = self._path(assembly["temp_path"])
            kind = MediaKind[assembly["kind"]]
            media_id = f"{kind.name}-{assembly['key']}"
            relative = _relative_path(
                assembly["device_id"], kind, media_id, assembly["source_name"],
                assembly["received_at_ms"],
            )
            final = self._path(relative)
            if (not temp.exists() and final.exists() and
                    final.stat().st_size == assembly["total_bytes"]):
                expected = (assembly["md5"] or "").lower()
                if not expected or self._digest(final) == expected:
                    connection.execute(
                        "INSERT OR IGNORE INTO media VALUES(?,?,?,?,?,?,?,?,?)",
                        (media_id, assembly["device_id"], assembly["event_id"],
                         kind.name, relative.as_posix(), assembly["source_name"],
                         assembly["total_bytes"], assembly["received_at_ms"], expected),
                    )
            if not temp.exists():
                connection.execute("DELETE FROM assemblies WHERE key=?", (assembly["key"],))
        for row in connection.execute("SELECT id,relative_path FROM media").fetchall():
            if not self._path(row["relative_path"]).exists():
                connection.execute("DELETE FROM media WHERE id=?", (row["id"],))

    @staticmethod
    def _digest(path: Path) -> str:
        digest = hashlib.md5()
        with path.open("rb") as file:
            for block in iter(lambda: file.read(64 * 1024), b""):
                digest.update(block)
        return digest.hexdigest()

    def ingest(self, device_id: str, kind: MediaKind, payload: bytes,
               received_at_ms: int) -> Media | None:
        with self._mutex:
            chunk = _parse(payload)
            if not chunk.event_id or not chunk.name:
                raise RuntimeError("malformed media payload")
            if not chunk.complete and not _valid_digest(chunk.digest):
                raise RuntimeError("media payload has no valid md5")
            if chunk.total > self.config.max_media_bytes:
                raise RuntimeError("media exceeds file size limit")
            quota = self.config.snapshot if kind is MediaKind.snapshot else self.config.record
            if chunk.total > quota.max_bytes:
                raise RuntimeError("media exceeds type capacity")

            key = "\n".join((device_id, kind.name, chunk.event_id, chunk.name))
            key_hash = _fnv1a(key)
            media_id = f"{kind.name}-{key_hash}"
            if self.get(media_id) is not None:
                return None

            if self.config.min_free_bytes:
                free = shutil.disk_usage(self.root).free
                if free < self.config.min_free_bytes + chunk.total:
                    raise RuntimeError("insufficient storage space")

            connection = self._db()
            assembly = connection.execute(
                "SELECT * FROM assemblies WHERE key=?", (key_hash,)
            ).fetchone()
            first_time = received_at_ms
            ranges = ""
            expected_digest = chunk.digest
            if assembly is not None:
                db_digest = (assembly["md5"] or "").lower()
                if (chunk.total != assembly["total_bytes"] or
                        (chunk.digest and chunk.digest != db_digest)):
                    return None
                first_time = assembly["received_at_ms"]
                ranges = assembly["ranges"]
                expected_digest = db_digest
                temp_relative = assembly["temp_path"]
            else:
                if chunk.total <= 0 or chunk.end >= chunk.total:
                    raise RuntimeError("invalid media range")
                count = connection.execute("SELECT COUNT(*) FROM assemblies").fetchone()[0]
                if count >= 256:
                    raise RuntimeError("too many concurrent media assemblies")
                temp_relative = f".incoming/{key_hash}.part"
                (self.root / ".incoming").mkdir(parents=True, exist_ok=True)
                connection.execute(
                    "INSERT INTO assemblies VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                    (key_hash, device_id, chunk.event_id, kind.name, chunk.name,
                     chunk.content_type, expected_digest, chunk.total, first_time,
                     temp_relative, ""),
                )

            if chunk.end >= chunk.total or len(chunk.data) != chunk.end - chunk.start + 1:
                return None
            temp_path = self._path(temp_relative)
            if _ranges_conflict(ranges, chunk.start, chunk.end, temp_path, chunk.data):
                raise RuntimeError("conflicting media range")
            temp_path.parent.mkdir(parents=True, exist_ok=True)
            with temp_path.open("r+b" if temp_path.exists() else "w+b") as file:
                if file.seek(0, os.SEEK_END) < chunk.total:
                    file.truncate(chunk.total)
                file.seek(chunk.start)
                file.write(chunk.data)
                file.flush()
            ranges = _add_range(ranges, chunk.start, chunk.end)
            connection.execute("UPDATE assemblies SET ranges=? WHERE key=?",
                               (ranges, key_hash))
            if not chunk.complete and not _ranges_complete(ranges, chunk.total):
                return None
            if expected_digest and self._digest(temp_path) != expected_digest.lower():
                temp_path.unlink(missing_ok=True)
                connection.execute("DELETE FROM assemblies WHERE key=?", (key_hash,))
                raise RuntimeError("media checksum mismatch")

            used = connection.execute(
                "SELECT COALESCE(SUM(size_bytes),0) FROM media WHERE kind=?", (kind.name,)
            ).fetchone()[0]
            if used + chunk.total > quota.max_bytes:
                remaining = used
                while remaining + chunk.total > quota.max_bytes:
                    oldest = connection.execute(
                        "SELECT id,relative_path,size_bytes FROM media WHERE kind=? "
                        "ORDER BY received_at_ms,id LIMIT 1", (kind.name,),
                    ).fetchone()
                    if oldest is None:
                        raise RuntimeError("media quota cannot be satisfied")
                    try:
                        self._path(oldest["relative_path"]).unlink()
                    except FileNotFoundError:
                        pass
                    except OSError as error:
                        raise RuntimeError("media quota eviction failed") from error
                    connection.execute("DELETE FROM media WHERE id=?", (oldest["id"],))
                    remaining = max(0, remaining - oldest["size_bytes"])

            relative = _relative_path(device_id, kind, media_id, chunk.name, first_time)
            final_path = self._path(relative)
            final_path.parent.mkdir(parents=True, exist_ok=True)
            os.replace(temp_path, final_path)
            connection.execute(
                "INSERT INTO media VALUES(?,?,?,?,?,?,?,?,?)",
                (media_id, device_id, chunk.event_id, kind.name, relative.as_posix(),
                 chunk.name, chunk.total, first_time, expected_digest),
            )
            connection.execute("DELETE FROM assemblies WHERE key=?", (key_hash,))
            result = Media(media_id, device_id, chunk.event_id, kind, relative,
                           chunk.name, chunk.total, first_time)
            self.maintain(received_at_ms)
            return result

    def list(self, filter: MediaFilter) -> list[Media]:
        with self._mutex:
            clauses = ["1=1"]
            values: list[object] = []
            if filter.device_id:
                clauses.append("device_id=?")
                values.append(filter.device_id)
            if filter.kind is not None:
                clauses.append("kind=?")
                values.append(filter.kind.name)
            if filter.from_ms is not None:
                clauses.append("received_at_ms>=?")
                values.append(filter.from_ms)
            if filter.until_ms is not None:
                clauses.append("received_at_ms<=?")
                values.append(filter.until_ms)
            values.extend((filter.limit, filter.offset))
            rows = self._db().execute(
                "SELECT id,device_id,event_id,kind,relative_path,source_name,size_bytes,"
                "received_at_ms FROM media WHERE " + " AND ".join(clauses) +
                " ORDER BY received_at_ms DESC,id DESC LIMIT ? OFFSET ?", values,
            ).fetchall()
            return [_media(row) for row in rows]

    def get(self, media_id: str) -> Media | None:
        with self._mutex:
            row = self._db().execute(
                "SELECT id,device_id,event_id,kind,relative_path,source_name,size_bytes,"
                "received_at_ms FROM media WHERE id=?", (media_id,),
            ).fetchone()
            return _media(row) if row is not None else None

    def maintain(self, now_ms: int) -> None:
        with self._mutex:
            connection = self._db()
            stale = connection.execute(
                "SELECT key,temp_path FROM assemblies WHERE received_at_ms<?",
                (now_ms - self.config.assembly_timeout_ms,),
            ).fetchall()
            for row in stale:
                try:
                    self._path(row["temp_path"]).unlink(missing_ok=True)
                except OSError:
                    continue
                connection.execute("DELETE FROM assemblies WHERE key=?", (row["key"],))

            for kind, quota in ((MediaKind.snapshot, self.config.snapshot),
                                (MediaKind.record, self.config.record)):
                threshold = now_ms - quota.retention_days * 86_400_000
                old_rows = connection.execute(
                    "SELECT id,relative_path FROM media WHERE kind=? AND received_at_ms<?",
                    (kind.name, threshold),
                ).fetchall()
                for row in old_rows:
                    try:
                        self._path(row["relative_path"]).unlink(missing_ok=True)
                    except OSError:
                        continue
                    connection.execute("DELETE FROM media WHERE id=?", (row["id"],))
                while True:
                    total = connection.execute(
                        "SELECT COALESCE(SUM(size_bytes),0) FROM media WHERE kind=?",
                        (kind.name,),
                    ).fetchone()[0]
                    if total <= quota.max_bytes:
                        break
                    oldest = connection.execute(
                        "SELECT id,relative_path FROM media WHERE kind=? "
                        "ORDER BY received_at_ms,id LIMIT 1", (kind.name,),
                    ).fetchone()
                    if oldest is None:
                        break
                    try:
                        self._path(oldest["relative_path"]).unlink(missing_ok=True)
                    except OSError:
                        break
                    connection.execute("DELETE FROM media WHERE id=?", (oldest["id"],))

    def close(self) -> None:
        with self._mutex:
            if self._connection is not None:
                self._connection.close()
                self._connection = None
            if self._lock_file is not None:
                if os.name != "nt":
                    import fcntl
                    fcntl.flock(self._lock_file.fileno(), fcntl.LOCK_UN)
                self._lock_file.close()
                self._lock_file = None

    def __enter__(self) -> Storage:
        return self

    def __exit__(self, _type, _value, _traceback) -> None:
        self.close()
