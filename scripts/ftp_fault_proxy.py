#!/usr/bin/env python3
"""Fault-injecting FTP stub server and TCP proxy for Slippi/Nintendont repros.

Runs either:
  1. Standalone stub FTP server (default, when --upstream is omitted) while the
     real FTP server is stopped. Supports USER, PASS, TYPE, SYST, PWD, CWD,
     MKD, NOOP, SIZE, REST, PASV, STOR, and QUIT with in-memory SIZE tracking.
  2. Transparent TCP proxy (--upstream HOST:PORT) in front of the real FTP server,
     rewriting PASV 227 addresses and injecting faults on control or data sockets.
"""

from __future__ import annotations

import argparse
import fnmatch
import random
import re
import signal
import socket
import struct
import sys
import threading
import time
from dataclasses import dataclass, field


PASV_RE = re.compile(r"\((\d+),(\d+),(\d+),(\d+),(\d+),(\d+)\)")
LINE_CODE_RE = re.compile(r"^(\d{3})([ -])")


def log(conn_id: int | str, msg: str) -> None:
    now = time.time()
    lt = time.localtime(now)
    ms = int((now - int(now)) * 1000)
    ts = f"{lt.tm_hour:02d}:{lt.tm_min:02d}:{lt.tm_sec:02d}.{ms:03d}"
    print(f"{ts} [{conn_id}] {msg}", flush=True)


def parse_port_range(raw: str) -> tuple[int, int]:
    parts = raw.strip().split("-", maxsplit=1)
    if len(parts) != 2:
        raise argparse.ArgumentTypeError("port range must be START-END")
    start, end = int(parts[0]), int(parts[1])
    if start <= 0 or end < start or end > 65535:
        raise argparse.ArgumentTypeError("invalid port range")
    return start, end


def parse_host_port(raw: str) -> tuple[str, int]:
    if ":" not in raw:
        raise argparse.ArgumentTypeError("upstream must be HOST:PORT")
    host, port_s = raw.rsplit(":", maxsplit=1)
    return host.strip(), int(port_s)


def format_pasv(ip_str: str, port: int) -> str:
    octets = ip_str.split(".")
    if len(octets) != 4:
        octets = ["127", "0", "0", "1"]
    p1, p2 = (port >> 8) & 0xFF, port & 0xFF
    return f"227 Entering Passive Mode ({','.join(octets)},{p1},{p2})."


def is_aux_file(arg: str) -> bool:
    return arg.strip().lower().endswith((".meta.json", ".diag.json"))


def send_rst(sock: socket.socket | None) -> None:
    if sock is None:
        return
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    except OSError:
        pass
    try:
        sock.close()
    except OSError:
        pass


def safe_close(sock: socket.socket | None) -> None:
    if sock is None:
        return
    try:
        sock.close()
    except OSError:
        pass


def send_line(sock: socket.socket, line: str) -> None:
    if not line.endswith("\n"):
        line += "\r\n"
    sock.sendall(line.encode("utf-8", errors="replace"))


class LineReader:
    def __init__(self, sock: socket.socket) -> None:
        self._sock = sock
        self._buf = bytearray()

    def read_line(self) -> bytes | None:
        while True:
            idx = self._buf.find(b"\n")
            if idx != -1:
                line = bytes(self._buf[: idx + 1])
                del self._buf[: idx + 1]
                return line
            chunk = self._sock.recv(4096)
            if not chunk:
                if self._buf:
                    line = bytes(self._buf)
                    self._buf.clear()
                    return line
                return None
            self._buf.extend(chunk)


class PortPool:
    def __init__(self, start: int, end: int) -> None:
        self._ports = list(range(start, end + 1))
        self._idx = 0
        self._lock = threading.Lock()

    def acquire_listener(self, bind_host: str = "0.0.0.0") -> tuple[socket.socket, int]:
        last_err: Exception | None = None
        with self._lock:
            n = len(self._ports)
            for _ in range(n):
                port = self._ports[self._idx]
                self._idx = (self._idx + 1) % n
                sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                try:
                    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                    sock.bind((bind_host, port))
                    sock.listen(1)
                    return sock, port
                except OSError as exc:
                    last_err = exc
                    safe_close(sock)
        raise RuntimeError(f"No free PASV ports in pool: {last_err}")


class FaultBudget:
    def __init__(self, max_faults: int) -> None:
        self._max = max_faults
        self._used = 0
        self._lock = threading.Lock()

    def try_consume(self) -> bool:
        with self._lock:
            if self._max > 0 and self._used >= self._max:
                return False
            self._used += 1
            return True


@dataclass
class FaultConfig:
    listen_host: str
    listen_port: int
    upstream: tuple[str, int] | None
    pasv_ip: str | None
    pasv_ports: PortPool
    fault: str
    at: str
    duration: float
    data_bytes: int
    data_after_sec: float
    data_action: str
    data_delay_ms: int
    include_aux: bool
    budget: FaultBudget
    stop_event: threading.Event
    data_bytes_max: int = 0
    reject_globs: list[str] = field(default_factory=list)
    reject_code: int = 553
    _alt_idx: int = 0
    _alt_lock: threading.Lock = field(default_factory=threading.Lock)

    def next_data_action(self) -> str:
        if self.data_action != "alternate":
            return self.data_action
        with self._alt_lock:
            action = "rst" if (self._alt_idx % 2 == 0) else "blackhole"
            self._alt_idx += 1
        return action


def matches_reject_glob(cfg: FaultConfig, filename: str) -> bool:
    return any(fnmatch.fnmatch(filename, pat) for pat in cfg.reject_globs)


def resolve_pasv_ip(cfg: FaultConfig, client_sock: socket.socket) -> str:
    if cfg.pasv_ip:
        return cfg.pasv_ip
    local_ip = client_sock.getsockname()[0]
    if local_ip in ("0.0.0.0", "::", ""):
        return "127.0.0.1"
    return local_ip


def hold_blackhole(cfg: FaultConfig, conn_id: int | str, label: str, duration: float) -> bool:
    """Block silently without sending FIN/RST/ACK bytes.

    Returns True if duration was finite and elapsed (caller may continue),
    or False if infinite/stopped (caller should keep connection silent or exit).
    """
    if duration > 0:
        log(conn_id, f"FAULT blackhole ({label}) sleeping {duration:.2f}s without replying")
        cfg.stop_event.wait(duration)
        return not cfg.stop_event.is_set()
    log(conn_id, f"FAULT blackhole ({label}) holding socket silent indefinitely (Ctrl-C to exit)")
    while not cfg.stop_event.is_set():
        cfg.stop_event.wait(0.5)
    return False


def apply_stage_fault(
    cfg: FaultConfig,
    conn_id: int | str,
    stage: str,
    client_sock: socket.socket,
    *,
    is_aux: bool = False,
    extra_sock: socket.socket | None = None,
) -> str:
    """Check and execute a stage fault (--at).

    Returns 'ok' to continue normally, or 'abort' if connection was killed/held.
    """
    if cfg.fault not in ("blackhole", "delay", "rst", "close"):
        return "ok"
    if stage.upper() != cfg.at.upper():
        return "ok"
    if is_aux and not cfg.include_aux and stage.upper() in ("STOR", "STOR_DATA", "226"):
        log(conn_id, f"Skipping stage fault at {stage} for auxiliary file")
        return "ok"
    if not cfg.budget.try_consume():
        log(conn_id, f"Fault budget exhausted; passing {stage} through")
        return "ok"

    if cfg.fault == "delay":
        log(conn_id, f"FAULT delay at {stage}: sleeping {cfg.duration:.2f}s")
        cfg.stop_event.wait(cfg.duration)
        return "abort" if cfg.stop_event.is_set() else "ok"

    if cfg.fault == "rst":
        log(conn_id, f"FAULT rst at {stage}: sending TCP RST")
        send_rst(client_sock)
        safe_close(extra_sock)
        return "abort"

    if cfg.fault == "close":
        log(conn_id, f"FAULT close at {stage}: closing socket cleanly (FIN)")
        safe_close(client_sock)
        safe_close(extra_sock)
        return "abort"

    if cfg.fault == "blackhole":
        resumed = hold_blackhole(cfg, conn_id, stage, cfg.duration)
        return "ok" if resumed else "abort"

    return "ok"


def execute_data_drop_action(
    cfg: FaultConfig,
    conn_id: int | str,
    data_sock: socket.socket,
    upstream_data_sock: socket.socket | None = None,
) -> tuple[str, str]:
    """Execute --data-action when drop-data-after triggers.

    Returns (outcome, action) where outcome is 'continue' or 'stop'.
    """
    action = cfg.next_data_action()
    if action == "rst":
        log(conn_id, "FAULT drop-data-after action=rst: sending TCP RST on data socket")
        send_rst(data_sock)
        send_rst(upstream_data_sock)
        return "stop", action
    if action == "close":
        log(conn_id, "FAULT drop-data-after action=close: closing data socket (FIN)")
        safe_close(data_sock)
        safe_close(upstream_data_sock)
        return "stop", action
    if action == "delay":
        log(conn_id, f"FAULT drop-data-after action=delay: pausing data for {cfg.duration:.2f}s")
        cfg.stop_event.wait(cfg.duration)
        return ("stop" if cfg.stop_event.is_set() else "continue"), action
    if action == "blackhole":
        resumed = hold_blackhole(cfg, conn_id, "data-channel", cfg.duration)
        return ("continue" if resumed else "stop"), action
    return "stop", action


def drain_or_relay_data(
    cfg: FaultConfig,
    conn_id: int | str,
    data_sock: socket.socket,
    *,
    is_aux: bool,
    upstream_data_sock: socket.socket | None = None,
    on_bytes=None,
    capture_buf: bytearray | None = None,
    capture_limit: int = 4096,
) -> tuple[int, bool, str]:
    """Read bytes from client data_sock (optionally relaying to upstream_data_sock).

    Returns (bytes_received, aborted_by_fault, used_action).
    """
    total = 0
    started = time.monotonic()
    used_action = ""

    if apply_stage_fault(
        cfg, conn_id, "STOR_DATA", data_sock, is_aux=is_aux, extra_sock=upstream_data_sock
    ) == "abort":
        return 0, True, "blackhole" if cfg.fault == "blackhole" else cfg.fault

    drop_armed = cfg.fault == "drop-data-after" and (not is_aux or cfg.include_aux)
    slow_armed = cfg.fault == "slow-data" and (not is_aux or cfg.include_aux)
    drop_triggered = False

    if drop_armed and cfg.data_bytes_max > cfg.data_bytes > 0:
        target_bytes = random.randint(cfg.data_bytes, cfg.data_bytes_max)
        log(conn_id, f"drop-data-after armed with randomized target_bytes={target_bytes}")
    else:
        target_bytes = cfg.data_bytes

    def maybe_trigger_drop() -> str | None:
        nonlocal drop_armed, drop_triggered, used_action
        if not drop_armed or drop_triggered:
            return None
        bytes_hit = target_bytes > 0 and total >= target_bytes
        time_hit = cfg.data_after_sec > 0 and (time.monotonic() - started) >= cfg.data_after_sec
        immediate = target_bytes == 0 and cfg.data_after_sec == 0
        if bytes_hit or time_hit or immediate:
            if not cfg.budget.try_consume():
                log(conn_id, "Fault budget exhausted; skipping drop-data-after")
                drop_armed = False
                return None
            drop_triggered = True
            log(
                conn_id,
                f"drop-data-after triggered at bytes={total} elapsed={time.monotonic() - started:.2f}s",
            )
            outcome, action = execute_data_drop_action(cfg, conn_id, data_sock, upstream_data_sock)
            used_action = action
            return outcome
        return None

    if drop_armed and target_bytes == 0 and cfg.data_after_sec == 0:
        outcome = maybe_trigger_drop()
        if outcome == "stop":
            return total, True, used_action

    read_size = 1024 if slow_armed else 16384
    if drop_armed and 0 < target_bytes < read_size:
        read_size = max(1, target_bytes)

    data_sock.settimeout(0.5 if drop_armed and cfg.data_after_sec > 0 else 60.0)

    while not cfg.stop_event.is_set():
        if drop_armed and cfg.data_after_sec > 0:
            outcome = maybe_trigger_drop()
            if outcome == "stop":
                return total, True, used_action

        try:
            chunk = data_sock.recv(read_size)
        except socket.timeout:
            if drop_armed and cfg.data_after_sec > 0:
                continue
            log(conn_id, f"Data socket read timeout after {total} bytes")
            return total, True, used_action
        except OSError as exc:
            log(conn_id, f"Data socket read error after {total} bytes: {exc}")
            return total, True, used_action

        if not chunk:
            break

        total += len(chunk)
        if capture_buf is not None and len(capture_buf) < capture_limit:
            take = min(len(chunk), capture_limit - len(capture_buf))
            capture_buf.extend(chunk[:take])
        if on_bytes is not None:
            on_bytes(len(chunk))
        if upstream_data_sock is not None:
            try:
                upstream_data_sock.sendall(chunk)
            except OSError as exc:
                log(conn_id, f"Upstream data send error after {total} bytes: {exc}")
                return total, True, used_action

        outcome = maybe_trigger_drop()
        if outcome == "stop":
            return total, True, used_action

        if slow_armed and cfg.data_delay_ms > 0:
            time.sleep(cfg.data_delay_ms / 1000.0)

    return total, False, used_action


# ---------------------------------------------------------------------------
# Standalone stub FTP mode
# ---------------------------------------------------------------------------


class StandaloneStore:
    def __init__(self) -> None:
        self._sizes: dict[str, int] = {}
        self._lock = threading.Lock()

    def get_size(self, name: str) -> int | None:
        with self._lock:
            return self._sizes.get(name)

    def reset_file(self, name: str, start_offset: int) -> None:
        with self._lock:
            self._sizes[name] = start_offset

    def add_bytes(self, name: str, count: int) -> int:
        with self._lock:
            self._sizes[name] = self._sizes.get(name, 0) + count
            return self._sizes[name]


def normalize_ftp_path(cwd: str, arg: str) -> str:
    raw = arg.strip().replace("\\", "/")
    if not raw.startswith("/"):
        raw = f"{cwd.rstrip('/')}/{raw}"
    return raw.lstrip("/")


def handle_standalone_client(
    cfg: FaultConfig,
    client_sock: socket.socket,
    conn_id: int,
    store: StandaloneStore,
) -> None:
    reader = LineReader(client_sock)
    cwd = "/"
    restart_pos = 0
    pasv_listener: socket.socket | None = None

    try:
        if apply_stage_fault(cfg, conn_id, "banner", client_sock) == "abort":
            return
        send_line(client_sock, "220 slippi-fault-stub FTP ready.")

        while not cfg.stop_event.is_set():
            raw = reader.read_line()
            if raw is None:
                log(conn_id, "Client closed control connection (EOF)")
                break
            line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
            if not line:
                continue
            parts = line.split(maxsplit=1)
            cmd = parts[0].upper()
            arg = parts[1] if len(parts) > 1 else ""
            shown_arg = "<redacted>" if cmd == "PASS" else arg
            log(conn_id, f"C->S {cmd} {shown_arg}".rstrip())

            is_aux = cmd == "STOR" and is_aux_file(arg)
            if apply_stage_fault(cfg, conn_id, cmd, client_sock, is_aux=is_aux) == "abort":
                break

            if cmd == "USER":
                send_line(client_sock, "331 Password required.")
            elif cmd == "PASS":
                send_line(client_sock, "230 Login successful.")
            elif cmd == "TYPE":
                send_line(client_sock, f"200 Type set to {arg or 'I'}.")
            elif cmd == "SYST":
                send_line(client_sock, "215 UNIX Type: L8")
            elif cmd == "PWD":
                send_line(client_sock, f'257 "{cwd}" is the current directory.')
            elif cmd == "CWD":
                cwd = "/" + normalize_ftp_path("/", arg) if arg else "/"
                send_line(client_sock, "250 Directory successfully changed.")
            elif cmd in ("MKD", "XMKD"):
                send_line(client_sock, f'257 "{arg}" created.')
            elif cmd == "NOOP":
                send_line(client_sock, "200 NOOP ok.")
            elif cmd == "SIZE":
                key = normalize_ftp_path(cwd, arg)
                size = store.get_size(key)
                if size is None:
                    send_line(client_sock, f"550 {arg} not found.")
                else:
                    log(conn_id, f"S->C 213 {size} (file={key})")
                    send_line(client_sock, f"213 {size}")
            elif cmd == "REST":
                try:
                    marker = int(arg.strip())
                    if marker < 0:
                        raise ValueError
                except ValueError:
                    send_line(client_sock, "501 Invalid REST offset.")
                else:
                    restart_pos = marker
                    send_line(client_sock, f"350 Restarting at position {marker}.")
            elif cmd == "PASV":
                safe_close(pasv_listener)
                pasv_listener, port = cfg.pasv_ports.acquire_listener(cfg.listen_host)
                pasv_ip = resolve_pasv_ip(cfg, client_sock)
                reply = format_pasv(pasv_ip, port)
                log(conn_id, f"S->C {reply} (listening on {cfg.listen_host}:{port})")
                send_line(client_sock, reply)
            elif cmd == "STOR":
                if matches_reject_glob(cfg, arg.strip()):
                    log(conn_id, f"FAULT reject-glob matched STOR '{arg}': replying {cfg.reject_code}")
                    restart_pos = 0
                    safe_close(pasv_listener)
                    pasv_listener = None
                    send_line(client_sock, f"{cfg.reject_code} Permission denied (injected fault).")
                    continue
                key = normalize_ftp_path(cwd, arg)
                start_offset = restart_pos
                restart_pos = 0
                if pasv_listener is None:
                    send_line(client_sock, "425 Use PASV first.")
                    continue
                if start_offset == 0:
                    store.reset_file(key, 0)
                else:
                    existing = store.get_size(key)
                    if existing is None or start_offset > existing:
                        send_line(client_sock, f"554 Invalid REST offset {start_offset}.")
                        continue
                    store.reset_file(key, start_offset)

                pasv_listener.settimeout(15.0)
                try:
                    data_sock, data_peer = pasv_listener.accept()
                except socket.timeout:
                    safe_close(pasv_listener)
                    pasv_listener = None
                    send_line(client_sock, "425 Timed out waiting for data connection.")
                    continue
                safe_close(pasv_listener)
                pasv_listener = None
                log(conn_id, f"Data socket connected from {data_peer[0]}:{data_peer[1]} for {key} (offset={start_offset})")

                send_line(client_sock, "150 File status okay. About to open data connection.")
                diag_buf = bytearray() if key.lower().endswith(".diag.json") else None
                received, aborted, used_action = drain_or_relay_data(
                    cfg,
                    conn_id,
                    data_sock,
                    is_aux=is_aux,
                    on_bytes=lambda n, k=key: store.add_bytes(k, n),
                    capture_buf=diag_buf,
                )
                if aborted and (
                    (cfg.fault == "blackhole" and cfg.at.upper() == "STOR_DATA")
                    or used_action == "blackhole"
                ):
                    # Leave data_sock untouched if blackholed forever; also exit control loop cleanly.
                    log(conn_id, f"STOR '{key}' aborted (data blackhole, rx={received} B)")
                    break

                safe_close(data_sock)
                log(conn_id, f"STOR '{key}' data closed rx={received} B total={store.get_size(key)} B aborted={aborted}")
                if diag_buf is not None:
                    log(conn_id, f"DIAG '{key}' body={diag_buf.decode('utf-8', errors='replace')}")
                if aborted:
                    send_line(client_sock, "426 Connection closed; transfer aborted.")
                    continue

                if apply_stage_fault(cfg, conn_id, "226", client_sock, is_aux=is_aux) == "abort":
                    break
                send_line(client_sock, "226 Transfer complete.")
            elif cmd == "QUIT":
                send_line(client_sock, "221 Goodbye.")
                break
            else:
                send_line(client_sock, f"502 Command {cmd} not implemented.")
    except (OSError, BrokenPipeError) as exc:
        log(conn_id, f"Control socket error: {exc}")
    finally:
        safe_close(pasv_listener)
        if not (cfg.fault == "blackhole" and cfg.duration <= 0):
            safe_close(client_sock)
        log(conn_id, "Control session finished")


# ---------------------------------------------------------------------------
# Proxy mode (--upstream HOST:PORT)
# ---------------------------------------------------------------------------


@dataclass
class ProxyTransfer:
    listen_sock: socket.socket
    local_port: int
    upstream_host: str
    upstream_port: int
    stor_event: threading.Event = field(default_factory=threading.Event)
    done_event: threading.Event = field(default_factory=threading.Event)
    is_aux: bool = False
    filename: str = ""
    aborted: bool = False
    rejected: bool = False
    blackholed: bool = False


def read_ftp_response(reader: LineReader) -> list[bytes] | None:
    lines: list[bytes] = []
    expected_code: str | None = None
    while True:
        raw = reader.read_line()
        if raw is None:
            return lines if lines else None
        lines.append(raw)
        text = raw.decode("utf-8", errors="replace").rstrip("\r\n")
        match = LINE_CODE_RE.match(text)
        if expected_code is None:
            if match and match.group(2) == "-":
                expected_code = match.group(1)
                continue
            return lines
        if match and match.group(1) == expected_code and match.group(2) == " ":
            return lines


def run_proxy_data_relay(
    cfg: FaultConfig,
    conn_id: int,
    xfer: ProxyTransfer,
) -> None:
    client_data: socket.socket | None = None
    upstream_data: socket.socket | None = None
    try:
        xfer.listen_sock.settimeout(15.0)
        try:
            client_data, peer = xfer.listen_sock.accept()
        except OSError as exc:
            log(conn_id, f"Proxy data accept failed: {exc}")
            return
        finally:
            safe_close(xfer.listen_sock)

        log(conn_id, f"Proxy data accepted {peer[0]}:{peer[1]} -> upstream {xfer.upstream_host}:{xfer.upstream_port}")
        try:
            upstream_data = socket.create_connection((xfer.upstream_host, xfer.upstream_port), timeout=10.0)
        except OSError as exc:
            log(conn_id, f"Proxy upstream data connect failed: {exc}")
            safe_close(client_data)
            return

        # Wait briefly for STOR <filename> so we know whether this transfer is aux (.meta.json/.diag.json).
        xfer.stor_event.wait(timeout=5.0)
        if xfer.rejected:
            log(conn_id, "Proxy data aborted (rejected STOR)")
            return
        diag_buf = bytearray() if xfer.filename.lower().endswith(".diag.json") else None
        rx, aborted, used_action = drain_or_relay_data(
            cfg,
            conn_id,
            client_data,
            is_aux=xfer.is_aux,
            upstream_data_sock=upstream_data,
            capture_buf=diag_buf,
        )
        xfer.aborted = aborted
        xfer.blackholed = aborted and used_action == "blackhole" and cfg.duration <= 0
        log(conn_id, f"Proxy data finished rx={rx} B aborted={aborted}")
        if diag_buf is not None:
            log(conn_id, f"DIAG '{xfer.filename}' body={diag_buf.decode('utf-8', errors='replace')}")
    finally:
        if not xfer.blackholed:
            safe_close(client_data)
            safe_close(upstream_data)
        xfer.done_event.set()


def handle_proxy_client(
    cfg: FaultConfig,
    client_sock: socket.socket,
    conn_id: int,
) -> None:
    assert cfg.upstream is not None
    up_host, up_port = cfg.upstream
    try:
        upstream_sock = socket.create_connection((up_host, up_port), timeout=10.0)
    except OSError as exc:
        log(conn_id, f"Failed to connect upstream {up_host}:{up_port}: {exc}")
        safe_close(client_sock)
        return

    c_reader = LineReader(client_sock)
    u_reader = LineReader(upstream_sock)
    pending_xfer: ProxyTransfer | None = None
    active_xfer: ProxyTransfer | None = None

    try:
        banner = read_ftp_response(u_reader)
        if not banner:
            log(conn_id, "Upstream closed before sending banner")
            return
        if apply_stage_fault(cfg, conn_id, "banner", client_sock, extra_sock=upstream_sock) == "abort":
            return
        for raw in banner:
            client_sock.sendall(raw)

        while not cfg.stop_event.is_set():
            raw_cmd = c_reader.read_line()
            if raw_cmd is None:
                log(conn_id, "Client closed control socket (EOF)")
                break
            line = raw_cmd.decode("utf-8", errors="replace").rstrip("\r\n")
            if not line:
                continue
            parts = line.split(maxsplit=1)
            cmd = parts[0].upper()
            arg = parts[1] if len(parts) > 1 else ""
            shown = "<redacted>" if cmd == "PASS" else arg
            log(conn_id, f"C->S {cmd} {shown}".rstrip())

            is_aux = cmd == "STOR" and is_aux_file(arg)
            if cmd == "STOR" and matches_reject_glob(cfg, arg.strip()):
                log(conn_id, f"FAULT reject-glob matched STOR '{arg}': replying {cfg.reject_code}")
                if pending_xfer is not None:
                    pending_xfer.rejected = True
                    pending_xfer.stor_event.set()
                    safe_close(pending_xfer.listen_sock)
                    pending_xfer = None
                send_line(client_sock, f"{cfg.reject_code} Permission denied (injected fault).")
                continue
            if apply_stage_fault(cfg, conn_id, cmd, client_sock, is_aux=is_aux, extra_sock=upstream_sock) == "abort":
                break

            upstream_sock.sendall(raw_cmd)

            if cmd == "STOR" and pending_xfer is not None:
                active_xfer = pending_xfer
                pending_xfer = None
                active_xfer.is_aux = is_aux
                active_xfer.filename = arg.strip()
                active_xfer.stor_event.set()

            resp_lines = read_ftp_response(u_reader)
            if not resp_lines:
                log(conn_id, "Upstream closed control socket")
                break

            if cmd == "PASV":
                text = b"".join(resp_lines).decode("utf-8", errors="replace")
                m = PASV_RE.search(text)
                if m:
                    up_pasv_ip = ".".join(m.groups()[:4])
                    up_pasv_port = (int(m.group(5)) << 8) + int(m.group(6))
                    # If upstream advertised 0.0.0.0/private container IP unreachable directly, keep cfg.upstream host if needed.
                    target_ip = up_host if up_pasv_ip == "0.0.0.0" else up_pasv_ip
                    listen_sock, local_port = cfg.pasv_ports.acquire_listener(cfg.listen_host)
                    pasv_ip = resolve_pasv_ip(cfg, client_sock)
                    pending_xfer = ProxyTransfer(
                        listen_sock=listen_sock,
                        local_port=local_port,
                        upstream_host=target_ip,
                        upstream_port=up_pasv_port,
                    )
                    t = threading.Thread(
                        target=run_proxy_data_relay,
                        args=(cfg, conn_id, pending_xfer),
                        daemon=True,
                    )
                    t.start()
                    rewritten = format_pasv(pasv_ip, local_port)
                    log(conn_id, f"PASV rewrite upstream={target_ip}:{up_pasv_port} local={pasv_ip}:{local_port}")
                    send_line(client_sock, rewritten)
                    continue

            for raw in resp_lines:
                client_sock.sendall(raw)

            first_code = resp_lines[0][:3].decode("ascii", errors="ignore")
            if cmd == "STOR" and first_code in ("125", "150"):
                final_lines = read_ftp_response(u_reader)
                if not final_lines:
                    log(conn_id, "Upstream closed while waiting for 226")
                    break
                if apply_stage_fault(
                    cfg, conn_id, "226", client_sock, is_aux=is_aux, extra_sock=upstream_sock
                ) == "abort":
                    break
                for raw in final_lines:
                    client_sock.sendall(raw)
                active_xfer = None
            elif cmd == "QUIT":
                break
    except (OSError, BrokenPipeError) as exc:
        log(conn_id, f"Proxy control error: {exc}")
    finally:
        if pending_xfer is not None:
            safe_close(pending_xfer.listen_sock)
        if not (cfg.fault == "blackhole" and cfg.duration <= 0):
            safe_close(client_sock)
            safe_close(upstream_sock)
        log(conn_id, "Proxy session finished")


# ---------------------------------------------------------------------------
# Main server loop
# ---------------------------------------------------------------------------


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Slippi/Nintendont FTP fault-injection stub server & TCP proxy.")
    p.add_argument("--listen-host", default="0.0.0.0", help="Listen IP (default: 0.0.0.0)")
    p.add_argument("--listen-port", type=int, default=2121, help="Listen port (default: 2121)")
    p.add_argument("--upstream", type=parse_host_port, default=None, help="Optional HOST:PORT; omit for standalone stub mode")
    p.add_argument("--pasv-ip", default=None, help="IPv4 address to advertise in 227 PASV replies")
    p.add_argument("--pasv-ports", type=parse_port_range, default=(22100, 22199), help="Passive port range START-END (default: 22100-22199)")
    p.add_argument(
        "--fault",
        choices=("none", "blackhole", "delay", "rst", "close", "drop-data-after", "slow-data"),
        default="none",
        help="Fault mode to inject (default: none)",
    )
    p.add_argument(
        "--at",
        default="PASS",
        help="Stage trigger for blackhole/delay/rst/close: banner, USER, PASS, TYPE, SIZE, REST, PASV, STOR, STOR_DATA, 226 (default: PASS)",
    )
    p.add_argument("--duration", type=float, default=None, help="Seconds for delay (default 4.0) or finite blackhole (default 0.0 = forever)")
    p.add_argument("--data-bytes", type=int, default=16384, help="Bytes threshold for drop-data-after (default: 16384)")
    p.add_argument("--data-bytes-max", type=int, default=0, help="Upper bound for randomized drop-data-after byte threshold (0 = fixed --data-bytes)")
    p.add_argument("--data-after-sec", type=float, default=0.0, help="Seconds threshold for drop-data-after (default: 0.0)")
    p.add_argument("--data-action", choices=("blackhole", "rst", "close", "delay", "alternate"), default="blackhole", help="Action when drop-data-after fires (default: blackhole)")
    p.add_argument("--data-delay-ms", type=int, default=250, help="Per-1KB delay for slow-data in ms (default: 250)")
    p.add_argument("--max-faults", type=int, default=0, help="Max total fault injections across connections (0 = unlimited)")
    p.add_argument("--include-aux", action="store_true", help="Also fault .meta.json/.diag.json transfers (skipped by default)")
    p.add_argument("--reject-glob", action="append", default=[], help="Glob pattern for STOR filenames to permanently reject (e.g. '*M4*.slpz'); repeatable")
    p.add_argument("--reject-code", type=int, default=553, help="FTP reply code for --reject-glob matches (default: 553)")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    if args.duration is None:
        duration = 4.0 if args.fault == "delay" or (args.fault == "drop-data-after" and args.data_action == "delay") else 0.0
    else:
        duration = args.duration

    stop_event = threading.Event()
    cfg = FaultConfig(
        listen_host=args.listen_host,
        listen_port=args.listen_port,
        upstream=args.upstream,
        pasv_ip=args.pasv_ip,
        pasv_ports=PortPool(*args.pasv_ports),
        fault=args.fault,
        at=args.at.upper(),
        duration=duration,
        data_bytes=args.data_bytes,
        data_bytes_max=args.data_bytes_max,
        data_after_sec=args.data_after_sec,
        data_action=args.data_action,
        data_delay_ms=args.data_delay_ms,
        include_aux=args.include_aux,
        budget=FaultBudget(args.max_faults),
        stop_event=stop_event,
        reject_globs=args.reject_glob,
        reject_code=args.reject_code,
    )

    def handle_sig(signum, _frame):
        log("main", f"Received signal {signum}, shutting down...")
        stop_event.set()

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    server_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server_sock.bind((cfg.listen_host, cfg.listen_port))
    server_sock.listen(32)
    server_sock.settimeout(0.5)

    mode = f"proxy->{cfg.upstream[0]}:{cfg.upstream[1]}" if cfg.upstream else "standalone-stub"
    log(
        "main",
        f"Listening on {cfg.listen_host}:{cfg.listen_port} mode={mode} "
        f"fault={cfg.fault} at={cfg.at} duration={cfg.duration} max_faults={args.max_faults} "
        f"reject_globs={cfg.reject_globs}",
    )

    store = StandaloneStore()
    conn_seq = 0
    try:
        while not stop_event.is_set():
            try:
                client_sock, peer = server_sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            conn_seq += 1
            cid = conn_seq
            log(f"conn#{cid}", f"Accepted control connection from {peer[0]}:{peer[1]}")
            if cfg.upstream:
                target = handle_proxy_client
                t_args = (cfg, client_sock, cid)
            else:
                target = handle_standalone_client
                t_args = (cfg, client_sock, cid, store)
            threading.Thread(target=target, args=t_args, daemon=True).start()
    finally:
        safe_close(server_sock)
        log("main", "Stopped.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
