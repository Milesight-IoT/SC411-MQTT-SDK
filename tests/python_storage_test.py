import base64
import hashlib
import json
import struct
import tempfile
import unittest
from pathlib import Path

from sc411_mqtt_sdk import MediaFilter, MediaKind, MediaQuota, StorageConfig
from sc411_mqtt_sdk.storage import Storage, _fnv1a, _relative_path


FIRST_SEEN = 1796169599000
DEVICE = "AABBCCDDEE01"


def config(root: Path, snapshot_limit: int = 6, record_limit: int = 12,
           free_reserve: int = 0, timeout_ms: int = 5000) -> StorageConfig:
    return StorageConfig(
        root_dir=root,
        snapshot=MediaQuota(1, snapshot_limit),
        record=MediaQuota(2, record_limit),
        min_free_bytes=free_reserve,
        max_media_bytes=32,
        assembly_timeout_ms=timeout_ms,
    )


def photo(event_id: str, encoded: str) -> bytes:
    return json.dumps({
        "event_id": event_id,
        "filename": "capture.jpg",
        "base64": encoded,
    }, separators=(",", ":")).encode()


def fragment(start: int, end: int, data: bytes = b"abcdef",
             digest: str | None = None, endian: str = "<") -> bytes:
    header = json.dumps({
        "Content-Type": "video/mp4",
        "X-Event-ID": "record-event",
        "X-File-Name": "record.mp4",
        "X-File-MD5": digest or hashlib.md5(data).hexdigest(),
        "Content-Range": f"{start}-{end}/{len(data)}",
    }, separators=(",", ":")).encode()
    prefix = struct.pack(endian + "I", len(header) + 1)
    return prefix + header + b"\0" + data[start:end + 1]


class PythonStorageTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="sc411-py-storage-")
        self.root = Path(self.temp.name) / "SC411-存储"
        self.store = Storage(config(self.root))

    def tearDown(self):
        self.store.close()
        self.temp.cleanup()

    def test_out_of_order_fragments_restart_and_utc_hour(self):
        self.assertIsNone(self.store.ingest(
            DEVICE, MediaKind.record, fragment(3, 5), FIRST_SEEN
        ))
        self.store.close()
        self.store = Storage(config(self.root))
        media = self.store.ingest(
            DEVICE, MediaKind.record, fragment(0, 2), FIRST_SEEN + 2000
        )
        self.assertIsNotNone(media)
        self.assertEqual(media.received_at_ms, FIRST_SEEN)
        self.assertEqual(media.relative_path.as_posix().split("/")[1:5],
                         ["2026", "12", "01", "23"])
        self.assertEqual((self.root / media.relative_path).read_bytes(), b"abcdef")
        self.assertEqual(self.store.get(media.id), media)

    def test_quota_evicts_old_snapshots_without_deleting_records(self):
        old = self.store.ingest(
            "CameraSerial", MediaKind.snapshot, photo("old", "YWJjZGVm"), FIRST_SEEN
        )
        record = self.store.ingest(
            DEVICE, MediaKind.record, photo("record", "YWJj"), FIRST_SEEN
        )
        new = self.store.ingest(
            "CameraSerial", MediaKind.snapshot, photo("new", "YWJjZGVm"), FIRST_SEEN + 1
        )
        self.assertIsNone(self.store.get(old.id))
        self.assertFalse((self.root / old.relative_path).exists())
        self.assertIsNotNone(self.store.get(record.id))
        self.assertIsNotNone(self.store.get(new.id))
        self.assertEqual(self.store.list(MediaFilter(kind=MediaKind.record)), [record])

    def test_alarm_base64_storage_and_filter_pagination(self):
        first = self.store.ingest(
            DEVICE, MediaKind.snapshot, photo("one", "YQ=="), FIRST_SEEN
        )
        second = self.store.ingest(
            DEVICE, MediaKind.snapshot, photo("two", "Yg=="), FIRST_SEEN + 1
        )
        self.assertEqual(first.size_bytes, 1)
        self.assertEqual(self.store.list(MediaFilter(
            device_id=DEVICE, from_ms=FIRST_SEEN + 1, limit=1
        )), [second])
        self.assertIsNone(self.store.ingest(
            DEVICE, MediaKind.snapshot, photo("one", "YQ=="), FIRST_SEEN + 2
        ))

    def test_checksum_failure_clears_partial_state_for_retry(self):
        bad = fragment(0, 5, digest="0" * 32)
        with self.assertRaisesRegex(RuntimeError, "checksum mismatch"):
            self.store.ingest(DEVICE, MediaKind.record, bad, FIRST_SEEN)
        self.assertEqual(self.store._db().execute(
            "SELECT count(*) FROM assemblies"
        ).fetchone()[0], 0)
        media = self.store.ingest(
            DEVICE, MediaKind.record, fragment(0, 5), FIRST_SEEN + 1
        )
        self.assertEqual((self.root / media.relative_path).read_bytes(), b"abcdef")

    def test_overlapping_range_conflict_is_rejected(self):
        self.assertIsNone(self.store.ingest(
            DEVICE, MediaKind.record, fragment(0, 3), FIRST_SEEN
        ))
        bad = bytearray(fragment(1, 4))
        bad[-4] ^= 1
        with self.assertRaisesRegex(RuntimeError, "conflicting media range"):
            self.store.ingest(DEVICE, MediaKind.record, bytes(bad), FIRST_SEEN + 1)

    def test_expired_partial_is_removed(self):
        self.assertIsNone(self.store.ingest(
            DEVICE, MediaKind.record, fragment(0, 2), FIRST_SEEN
        ))
        self.store.maintain(FIRST_SEEN + 5001)
        self.assertEqual(self.store._db().execute(
            "SELECT count(*) FROM assemblies"
        ).fetchone()[0], 0)
        self.assertEqual(list((self.root / ".incoming").glob("*.part")), [])

    def test_process_lock_and_absolute_root(self):
        with self.assertRaisesRegex(RuntimeError, "storage root is locked"):
            Storage(config(self.root))
        relative = config(Path("relative-storage"))
        with self.assertRaisesRegex(ValueError, "absolute"):
            Storage(relative)

    def test_reserve_space_rejects_incoming_chunk(self):
        restrictive = config(self.root / "second", free_reserve=10**30)
        with Storage(restrictive) as store:
            with self.assertRaisesRegex(RuntimeError, "insufficient storage space"):
                store.ingest(DEVICE, MediaKind.snapshot, photo("space", "YQ=="), FIRST_SEEN)

    def test_existing_cpp_schema_and_final_rename_recovery(self):
        event_id = "crash-event"
        name = "crash.jpg"
        key = "\n".join((DEVICE, "snapshot", event_id, name))
        key_hash = _fnv1a(key)
        media_id = f"snapshot-{key_hash}"
        relative = _relative_path(DEVICE, MediaKind.snapshot, media_id, name, FIRST_SEEN)
        final = self.root / relative
        final.parent.mkdir(parents=True)
        final.write_bytes(b"crash-data")
        self.store._db().execute(
            "INSERT INTO assemblies VALUES(?,?,?,?,?,?,?,?,?,?,?)",
            (key_hash, DEVICE, event_id, "snapshot", name, "image/jpeg",
             hashlib.md5(b"crash-data").hexdigest(), len(b"crash-data"),
             FIRST_SEEN, f".incoming/{key_hash}.part", "0-9"),
        )
        self.store.close()
        self.store = Storage(config(self.root))
        media = self.store.get(media_id)
        self.assertIsNotNone(media)
        self.assertEqual((self.root / media.relative_path).read_bytes(), b"crash-data")
        self.assertEqual(self.store._db().execute(
            "SELECT count(*) FROM assemblies"
        ).fetchone()[0], 0)

    def test_ranges_are_checked_with_big_and_little_endian_headers(self):
        first = fragment(3, 5, endian=">")
        self.assertIsNone(self.store.ingest(DEVICE, MediaKind.record, first, FIRST_SEEN))
        media = self.store.ingest(
            DEVICE, MediaKind.record, fragment(0, 2, endian="<"), FIRST_SEEN + 1
        )
        self.assertEqual((self.root / media.relative_path).read_bytes(), b"abcdef")

    def test_disallowed_extensions_sanitized_and_safe_extensions_lowercased(self):
        large_store = Storage(StorageConfig(
            root_dir=self.root / "ext",
            snapshot=MediaQuota(1, 1024),
            record=MediaQuota(1, 1024),
            max_media_bytes=1024,
            assembly_timeout_ms=5000,
        ))
        try:
            for bad_name, kind, expected_ext in (
                ("evil.exe", MediaKind.snapshot, ".jpg"),
                ("script.bat", MediaKind.record, ".mp4"),
                ("run.ps1", MediaKind.snapshot, ".jpg"),
                ("photo.PNG", MediaKind.snapshot, ".png"),
                ("clip.MKV", MediaKind.record, ".mkv"),
            ):
                payload = json.dumps({
                    "event_id": f"ext-{bad_name}",
                    "filename": bad_name,
                    "base64": base64.b64encode(b"data").decode(),
                }, separators=(",", ":")).encode()
                media = large_store.ingest(DEVICE, kind, payload, FIRST_SEEN)
                self.assertEqual(media.relative_path.suffix, expected_ext)
        finally:
            large_store.close()

    def test_uppercase_md5_and_coalesced_large_overlap(self):
        data = b"Z" * (80 * 1024)
        large_store = Storage(StorageConfig(
            root_dir=self.root / "large",
            snapshot=MediaQuota(1, 1024 * 1024),
            record=MediaQuota(1, 1024 * 1024),
            max_media_bytes=1024 * 1024,
            assembly_timeout_ms=5000,
        ))
        try:
            upper_md5 = hashlib.md5(data).hexdigest().upper()
            self.assertIsNone(large_store.ingest(
                DEVICE, MediaKind.record,
                fragment(0, 70000, data=data, digest=upper_md5), FIRST_SEEN
            ))
            # Overlapping retransmission > 64 KiB exercises chunked comparison and coalescing.
            self.assertIsNone(large_store.ingest(
                DEVICE, MediaKind.record,
                fragment(1000, 75000, data=data, digest=upper_md5), FIRST_SEEN + 1
            ))
            ranges_row = large_store._db().execute(
                "SELECT ranges FROM assemblies"
            ).fetchone()[0]
            self.assertEqual(ranges_row, "0-75000")
            media = large_store.ingest(
                DEVICE, MediaKind.record,
                fragment(75001, len(data) - 1, data=data, digest=upper_md5), FIRST_SEEN + 2
            )
            self.assertIsNotNone(media)
            self.assertEqual((self.root / "large" / media.relative_path).read_bytes(), data)
        finally:
            large_store.close()


if __name__ == "__main__":
    unittest.main()
