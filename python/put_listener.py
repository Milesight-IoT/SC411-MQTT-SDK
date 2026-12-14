"""Embedded HTTP/HTTPS PUT listener for SC411 AWS S3 media uploads."""
from __future__ import annotations

from collections import deque
import contextlib
import hashlib
import os
import socket
import ssl
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Callable


@dataclass
class _Upload:
    part: Path
    max_bytes: int
    expires: float
    commit: Callable[[Path, int, str], bool]
    receiving: bool = False
    cancelled: bool = False


class PutListener:
    """Single-use token HTTP/HTTPS PUT receiver for SC411 cameras."""

    _WORKER_COUNT = 32
    _QUEUE_LIMIT = 256
    _MAX_UPLOADS = 4096
    _MAX_CREATED_DIRS = 64
    _MAX_404_DRAIN_BYTES = 256 * 1024

    def __init__(self) -> None:
        self._lifecycle_lock = threading.Lock()
        self._queue_lock = threading.Lock()
        self._queue_cv = threading.Condition(self._queue_lock)
        self._uploads_lock = threading.Lock()
        self._listener: socket.socket | None = None
        self._ssl_context: ssl.SSLContext | None = None
        self._port = 0
        self._running = False
        self._workers_stopping = False
        self._active_clients: set[socket.socket] = set()
        self._queued_clients: deque[tuple[socket.socket, float]] = deque()
        self._accept_thread: threading.Thread | None = None
        self._workers: list[threading.Thread] = []
        self._uploads: dict[str, _Upload] = {}
        self._created_dirs: set[str] = set()

    @property
    def port(self) -> int:
        with self._lifecycle_lock:
            return self._port

    def start(
        self,
        bind_host: str = "0.0.0.0",
        port: int = 0,
        tls_cert_file: str | Path = "",
        tls_key_file: str | Path = "",
    ) -> int:
        with self._lifecycle_lock:
            if self._running:
                return self._port
            host = bind_host or "0.0.0.0"
            try:
                socket.inet_pton(socket.AF_INET, host)
            except OSError as error:
                raise ValueError("Invalid HTTP upload bind_host IPv4 address") from error

            cert_str = str(tls_cert_file) if tls_cert_file else ""
            key_str = str(tls_key_file) if tls_key_file else ""
            if bool(cert_str) != bool(key_str):
                raise ValueError("Both tls_cert_file and tls_key_file are required for HTTPS upload TLS")
            ssl_context: ssl.SSLContext | None = None
            if cert_str:
                try:
                    ssl_context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
                    ssl_context.minimum_version = ssl.TLSVersion.TLSv1_2
                    ssl_context.load_cert_chain(certfile=cert_str, keyfile=key_str)
                except (OSError, ssl.SSLError) as error:
                    raise RuntimeError(f"Could not load HTTP upload TLS certificate or private key: {error}") from error

            listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            try:
                if os.name == "nt":
                    if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
                        with contextlib.suppress(OSError):
                            listener.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
                elif hasattr(socket, "SO_REUSEADDR"):
                    with contextlib.suppress(OSError):
                        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                listener.bind((host, port))
                listener.listen(128)
                bound_port = int(listener.getsockname()[1])
            except OSError as error:
                listener.close()
                raise RuntimeError(f"Could not start HTTP upload listener: {error}") from error

            self._ssl_context = ssl_context
            self._listener = listener
            self._port = bound_port
            self._running = True
            with self._queue_lock:
                self._workers_stopping = False
                self._queued_clients.clear()
            workers: list[threading.Thread] = []
            try:
                for index in range(self._WORKER_COUNT):
                    worker = threading.Thread(
                        target=self._worker_loop,
                        name=f"sc411-put-{index}",
                        daemon=True,
                    )
                    worker.start()
                    workers.append(worker)
                accept_thread = threading.Thread(
                    target=self._accept_loop,
                    name="sc411-put-accept",
                    daemon=True,
                )
                accept_thread.start()
            except BaseException:
                self._running = False
                self._listener = None
                self._port = 0
                self._ssl_context = None
                with self._queue_cv:
                    self._workers_stopping = True
                    while self._queued_clients:
                        queued_sock, _ = self._queued_clients.popleft()
                        with contextlib.suppress(OSError):
                            queued_sock.close()
                    self._queue_cv.notify_all()
                for worker in workers:
                    worker.join(timeout=5)
                with contextlib.suppress(OSError):
                    listener.shutdown(socket.SHUT_RDWR)
                with contextlib.suppress(OSError):
                    listener.close()
                raise
            self._workers = workers
            self._accept_thread = accept_thread
            return self._port

    def stop(self) -> None:
        with self._lifecycle_lock:
            if not self._running:
                return
            self._running = False
            listener = self._listener
            self._listener = None
            self._port = 0
            clients = list(self._active_clients)
            accept_thread = self._accept_thread
            self._accept_thread = None
            workers = list(self._workers)
            self._workers = []

        for client in clients:
            with contextlib.suppress(OSError):
                client.shutdown(socket.SHUT_RDWR)
        if listener is not None:
            with contextlib.suppress(OSError):
                listener.shutdown(socket.SHUT_RDWR)
            with contextlib.suppress(OSError):
                listener.close()
        if accept_thread is not None:
            accept_thread.join(timeout=5)
        with self._queue_cv:
            self._workers_stopping = True
            while self._queued_clients:
                queued_sock, _ = self._queued_clients.popleft()
                with contextlib.suppress(OSError):
                    queued_sock.close()
            self._queue_cv.notify_all()
        for worker in workers:
            worker.join(timeout=5)
        with self._lifecycle_lock:
            self._ssl_context = None
        with self._uploads_lock:
            self._uploads.clear()
            self._created_dirs.clear()

    def reserve(
        self,
        token: str,
        incoming_dir: Path,
        max_bytes: int,
        expires: float,
        commit: Callable[[Path, int, str], bool],
    ) -> bool:
        if not token or "/" in token or "\\" in token or ".." in token:
            return False
        dir_key = str(incoming_dir)
        now = time.monotonic()
        with self._uploads_lock:
            if dir_key not in self._created_dirs:
                if len(self._created_dirs) >= self._MAX_CREATED_DIRS:
                    self._created_dirs.clear()
                incoming_dir.mkdir(parents=True, exist_ok=True)
                self._created_dirs.add(dir_key)
            expired = [
                key for key, item in self._uploads.items()
                if not item.receiving and item.expires <= now
            ]
            for key in expired:
                self._uploads.pop(key, None)
            if len(self._uploads) >= self._MAX_UPLOADS or token in self._uploads:
                return False
            self._uploads[token] = _Upload(
                part=incoming_dir / f"put-{token}.part",
                max_bytes=max_bytes,
                expires=expires,
                commit=commit,
            )
            return True

    def cancel(self, token: str) -> None:
        with self._uploads_lock:
            item = self._uploads.get(token)
            if item is None:
                return
            if item.receiving:
                item.cancelled = True
            else:
                self._uploads.pop(token, None)

    @staticmethod
    def probe_local_ipv4(peer_host: str, peer_port: int) -> str:
        if not peer_host:
            return ""
        try:
            infos = socket.getaddrinfo(peer_host, peer_port or 80, socket.AF_INET, socket.SOCK_DGRAM)
        except OSError:
            return ""
        for _, _, _, _, sockaddr in infos:
            probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            try:
                probe.connect(sockaddr)
                local_ip = probe.getsockname()[0]
                if local_ip and local_ip != "0.0.0.0":
                    return local_ip
            except OSError:
                pass
            finally:
                probe.close()
        return ""

    def _accept_loop(self) -> None:
        while True:
            with self._lifecycle_lock:
                if not self._running or self._listener is None:
                    return
                listener = self._listener
            try:
                client, _ = listener.accept()
            except OSError:
                with self._lifecycle_lock:
                    if not self._running:
                        return
                continue
            pushed = False
            with self._queue_cv:
                if not self._workers_stopping and len(self._queued_clients) < self._QUEUE_LIMIT:
                    self._queued_clients.append((client, time.monotonic() + 5.0))
                    self._queue_cv.notify()
                    pushed = True
            if not pushed:
                with contextlib.suppress(OSError):
                    client.close()

    def _worker_loop(self) -> None:
        while True:
            with self._queue_cv:
                while not self._workers_stopping and not self._queued_clients:
                    self._queue_cv.wait()
                if self._workers_stopping and not self._queued_clients:
                    return
                client, deadline = self._queued_clients.popleft()
            try:
                self._handle_client(client, deadline)
            except Exception:
                pass

    @staticmethod
    def _safe_unlink(path: Path) -> None:
        with contextlib.suppress(OSError):
            path.unlink(missing_ok=True)

    @staticmethod
    def _parse_put_request(head_bytes: bytes) -> tuple[int, str, int, bool]:
        head = head_bytes.decode("latin-1")
        lines = head.split("\r\n")
        first = lines[0]
        prefix = "PUT /sc411-put/"
        version_pos = first.find(" HTTP/", len(prefix))
        if not first.startswith(prefix) or version_pos < 0:
            return 400, "", 0, False
        token = first[len(prefix):version_pos]
        if not token or "/" in token or "\\" in token or "?" in token or ".." in token:
            return 404, "", 0, False

        content_length: int | None = None
        expect_continue = False
        for line in lines[1:]:
            if ":" not in line:
                return 400, "", 0, False
            name, raw_value = line.split(":", 1)
            header_name = name.strip().lower()
            header_value = raw_value.strip().lower()
            if header_name == "transfer-encoding":
                return 400, "", 0, False
            if header_name == "content-length":
                if content_length is not None or not header_value.isascii() or not header_value.isdecimal():
                    return 400, "", 0, False
                content_length = int(header_value)
            elif header_name == "expect" and header_value == "100-continue":
                expect_continue = True

        if content_length is None or content_length <= 0:
            return 400, "", 0, False
        return 0, token, content_length, expect_continue

    @staticmethod
    def _recv_until(client: socket.socket, size: int, deadline: float,
                    refresh_state: list[float]) -> bytes:
        if isinstance(client, ssl.SSLSocket) and client.pending() > 0:
            try:
                return client.recv(size)
            except OSError:
                return b""
        now = time.monotonic()
        remaining = deadline - now
        if remaining <= 0:
            return b""
        target = min(60.0, remaining)
        last_timeout = refresh_state[1]
        if last_timeout <= 0.0 or target < last_timeout * 0.5 or now >= refresh_state[0]:
            client.settimeout(target)
            refresh_state[0] = now + 15.0
            refresh_state[1] = target
        try:
            return client.recv(size)
        except OSError:
            return b""

    @staticmethod
    def _send_status(client: socket.socket, code: int) -> None:
        if code == 200:
            line = b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
        elif code == 404:
            line = b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
        else:
            line = b"HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
        with contextlib.suppress(OSError):
            client.sendall(line)

    def _handle_client(self, raw_client: socket.socket, deadline: float) -> None:
        with self._lifecycle_lock:
            if not self._running:
                raw_client.close()
                return
            self._active_clients.add(raw_client)
            ssl_context = self._ssl_context
        conn: socket.socket = raw_client
        try:
            with contextlib.suppress(OSError):
                raw_client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            if ssl_context is not None:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    return
                try:
                    raw_client.settimeout(remaining)
                    tls_sock = ssl_context.wrap_socket(
                        raw_client, server_side=True, do_handshake_on_connect=False,
                    )
                    tls_sock.settimeout(remaining)
                    tls_sock.do_handshake()
                    conn = tls_sock
                except (OSError, ssl.SSLError):
                    return

            request = bytearray()
            header_end = -1
            refresh_state = [0.0, 0.0]
            while len(request) < 64 * 1024:
                chunk = self._recv_until(conn, 8192, deadline, refresh_state)
                if not chunk:
                    return
                request.extend(chunk)
                header_end = request.find(b"\r\n\r\n")
                if header_end >= 0:
                    break
            if header_end < 0:
                self._send_status(conn, 400)
                return

            error_status, token, content_length, expect_continue = self._parse_put_request(
                bytes(request[:header_end])
            )
            if error_status:
                self._send_status(conn, error_status)
                return

            initial = bytes(request[header_end + 4:])
            status = self._write_body(token, content_length, initial, conn, expect_continue)
            self._send_status(conn, status)
            if status == 404 and len(initial) < content_length:
                with contextlib.suppress(OSError):
                    conn.shutdown(socket.SHUT_WR)
                drain_until = time.monotonic() + 0.2
                drain_refresh = [0.0, 0.0]
                remaining = min(content_length - len(initial), self._MAX_404_DRAIN_BYTES)
                while remaining > 0:
                    data = self._recv_until(conn, min(8192, remaining), drain_until, drain_refresh)
                    if not data:
                        break
                    remaining -= len(data)
        finally:
            with self._lifecycle_lock:
                self._active_clients.discard(raw_client)
            if conn is not raw_client:
                with contextlib.suppress(OSError):
                    conn.close()
            with contextlib.suppress(OSError):
                raw_client.close()

    def _write_body(
        self,
        token: str,
        length: int,
        initial: bytes,
        client: socket.socket,
        expect_continue: bool,
    ) -> int:
        with self._uploads_lock:
            upload = self._uploads.get(token)
            if upload is None or upload.cancelled:
                return 404
            if upload.expires <= time.monotonic():
                if not upload.receiving:
                    self._uploads.pop(token, None)
                return 404
            if upload.receiving:
                return 404
            if length > upload.max_bytes or len(initial) > length:
                return 400
            upload.receiving = True
            part_path = upload.part
            commit = upload.commit

        io_ok, digest_hex = self._receive_file(part_path, length, initial, client, expect_continue)

        pre_commit_status = 0
        with self._uploads_lock:
            current = self._uploads.get(token)
            if current is None or current.cancelled:
                self._uploads.pop(token, None)
                pre_commit_status = 404
            elif not io_ok:
                if current.expires > time.monotonic():
                    current.receiving = False
                else:
                    self._uploads.pop(token, None)
                pre_commit_status = 400
        if pre_commit_status:
            self._safe_unlink(part_path)
            return pre_commit_status

        committed = bool(commit(part_path, length, digest_hex))
        if not committed:
            self._safe_unlink(part_path)
        with self._uploads_lock:
            current = self._uploads.get(token)
            if current is not None:
                if committed or current.cancelled or current.expires <= time.monotonic():
                    self._uploads.pop(token, None)
                else:
                    current.receiving = False
        return 200 if committed else 400

    def _receive_file(
        self,
        part_path: Path,
        length: int,
        initial: bytes,
        client: socket.socket,
        expect_continue: bool,
    ) -> tuple[bool, str]:
        try:
            md5 = hashlib.md5()
        except ValueError:
            md5 = None
        try:
            with part_path.open("wb") as file:
                if expect_continue:
                    client.sendall(b"HTTP/1.1 100 Continue\r\n\r\n")
                if initial:
                    file.write(initial)
                    if md5 is not None:
                        md5.update(initial)
                received = len(initial)
                deadline = time.monotonic() + 60.0 + length / 16384.0
                refresh_state = [0.0, 0.0]
                while received < length:
                    chunk = self._recv_until(
                        client, min(64 * 1024, length - received), deadline, refresh_state,
                    )
                    if not chunk:
                        return False, ""
                    file.write(chunk)
                    if md5 is not None:
                        md5.update(chunk)
                    received += len(chunk)
                file.flush()
        except OSError:
            return False, ""
        return received == length, (md5.hexdigest() if md5 is not None else "")
