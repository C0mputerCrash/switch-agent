#!/usr/bin/env python3
"""
Switch Agent PC Client & CLI (v1.3.1)
Talks to sys-agent (TCP 7777) and agent-runner.nro (TCP 28281) over LAN,
plus optional nxlinkStdio log receiver on TCP 28771.
Pure Python 3 standard library — zero external dependencies.
"""

from __future__ import annotations

import argparse
import http.client
import json
import os
import socket
import struct
import threading
import time
import urllib.parse
from pathlib import Path
from typing import Any, Dict, Optional, Tuple

DEFAULT_HOST = os.environ.get("SWITCH_AGENT_HOST", "192.168.1.100")
DEFAULT_PORT = int(os.environ.get("SWITCH_AGENT_PORT", "7777"))
DEFAULT_RUNNER_PORT = int(os.environ.get("SWITCH_RUNNER_PORT", "28281"))
DEFAULT_OWNER = os.environ.get("SWITCH_AGENT_OWNER", "")
NXLINK_STDIO_PORT = 28771
STREAM_CHUNK = 65536


def detect_local_ip_for(remote_host: str, remote_port: int = DEFAULT_PORT) -> str:
    """Find the local LAN IPv4 address used to reach the Switch."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((remote_host, remote_port))
        return s.getsockname()[0]
    except OSError:
        return ""
    finally:
        s.close()


class NxlinkLogCapture:
    """Listens on TCP 28771 for libnx nxlinkStdio() stdout/stderr streams."""

    def __init__(self, port: int = NXLINK_STDIO_PORT):
        self.port = port
        self._chunks: list[bytes] = []
        self._stop = threading.Event()
        self._sock: Optional[socket.socket] = None
        self._thread: Optional[threading.Thread] = None

    def start(self) -> bool:
        try:
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("0.0.0.0", self.port))
            srv.listen(2)
            srv.settimeout(0.25)
            self._sock = srv
            self._thread = threading.Thread(target=self._run, daemon=True)
            self._thread.start()
            return True
        except OSError:
            return False

    def _run(self) -> None:
        assert self._sock is not None
        while not self._stop.is_set():
            try:
                conn, _ = self._sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            conn.settimeout(0.25)
            try:
                while not self._stop.is_set():
                    try:
                        data = conn.recv(4096)
                        if not data:
                            break
                        self._chunks.append(data)
                    except socket.timeout:
                        continue
            except OSError:
                pass
            finally:
                conn.close()

    def stop(self) -> str:
        self._stop.set()
        if self._sock:
            try:
                self._sock.close()
            except OSError:
                pass
        if self._thread:
            self._thread.join(timeout=1.0)
        return b"".join(self._chunks).decode("utf-8", errors="replace")


class SwitchAgent:
    def __init__(
        self,
        host: str = DEFAULT_HOST,
        port: int = DEFAULT_PORT,
        runner_port: int = DEFAULT_RUNNER_PORT,
        owner: str = DEFAULT_OWNER,
        timeout: float = 15.0,
    ):
        self.host = host
        self.port = port
        self.runner_port = runner_port
        self.owner = owner
        self.timeout = timeout

    def _base_headers(self) -> Dict[str, str]:
        hdrs: Dict[str, str] = {}
        if self.owner:
            hdrs["X-Agent-Owner"] = self.owner
        return hdrs

    def _request(
        self,
        method: str,
        path: str,
        body: Optional[bytes] = None,
        content_type: str = "application/json",
        timeout: Optional[float] = None,
    ) -> Tuple[int, Dict[str, str], bytes]:
        conn = http.client.HTTPConnection(self.host, self.port, timeout=timeout or self.timeout)
        headers = self._base_headers()
        if body is not None:
            headers["Content-Type"] = content_type
            headers["Content-Length"] = str(len(body))
        try:
            conn.request(method, path, body=body, headers=headers)
            resp = conn.getresponse()
            data = resp.read()
            hdrs = {k.lower(): v for k, v in resp.getheaders()}
            return resp.status, hdrs, data
        finally:
            conn.close()

    def _json(
        self,
        method: str,
        path: str,
        payload: Optional[Dict[str, Any]] = None,
        timeout: Optional[float] = None,
    ) -> Dict[str, Any]:
        body = json.dumps(payload).encode("utf-8") if payload is not None else None
        status, _, data = self._request(method, path, body=body, timeout=timeout)
        try:
            parsed = json.loads(data.decode("utf-8", errors="replace"))
        except json.JSONDecodeError:
            parsed = {"ok": False, "raw": data.decode("utf-8", errors="replace")}
        parsed["_http_status"] = status
        return parsed

    def health(self) -> Dict[str, Any]:
        return self._json("GET", "/health")

    def status(self) -> Dict[str, Any]:
        return self._json("GET", "/status")

    def lock(self, owner: str, ttl_s: int = 1800) -> Dict[str, Any]:
        res = self._json("POST", "/lock", {"owner": owner, "ttl_s": ttl_s})
        if res.get("ok"):
            self.owner = owner
        return res

    def unlock(self, owner: Optional[str] = None, force: bool = False) -> Dict[str, Any]:
        eff_owner = owner if owner is not None else self.owner
        res = self._json("POST", "/unlock", {"owner": eff_owner, "force": 1 if force else 0})
        if res.get("ok") and eff_owner == self.owner:
            self.owner = ""
        return res

    def watchdog(
        self,
        timeout_s: Optional[int] = None,
        arm: Optional[bool] = None,
        reset_oc: Optional[bool] = None,
        persist: bool = False,
    ) -> Dict[str, Any]:
        payload: Dict[str, Any] = {}
        if timeout_s is not None:
            payload["timeout_s"] = int(timeout_s)
        if arm is not None:
            payload["arm"] = 1 if arm else 0
        if reset_oc is not None:
            payload["reset_oc"] = 1 if reset_oc else 0
        if persist:
            payload["persist"] = 1
        return self._json("POST", "/watchdog", payload)

    def reset_oc(self, check_home: bool = True) -> Dict[str, Any]:
        return self._json("POST", "/oc/reset", {"check_home": 1 if check_home else 0})

    def _arm_watchdog_best_effort(self) -> None:
        try:
            self.watchdog(arm=True)
        except OSError:
            pass

    def screenshot(self, out_path: Optional[str] = None, layer: str = "default") -> bytes:
        q = f"?layer={urllib.parse.quote(layer)}" if layer else ""
        status, _, data = self._request("GET", f"/screenshot{q}", timeout=10.0)
        if status != 200:
            raise RuntimeError(f"Screenshot failed (HTTP {status}): {data.decode('utf-8', errors='replace')}")
        if out_path:
            Path(out_path).parent.mkdir(parents=True, exist_ok=True)
            Path(out_path).write_bytes(data)
        return data

    def list_dir(self, remote_path: str) -> Dict[str, Any]:
        p = remote_path.replace("\\", "/")
        if not p.startswith("/"):
            p = "/" + p
        q = urllib.parse.urlencode({"path": p})
        return self._json("GET", f"/list?{q}", timeout=20.0)

    def download(
        self,
        remote_path: str,
        local_path: Optional[str] = None,
        offset: int = 0,
        length: int = 0,
        timeout: float = 120.0,
    ) -> Dict[str, Any]:
        """Stream a file from the Switch in 64 KiB chunks.
        Supports negative offset (last N bytes) and handles HTTP 423 Locked cleanly."""
        p = remote_path.replace("\\", "/")
        if not p.startswith("/"):
            p = "/" + p
        q = urllib.parse.urlencode({"path": p, "offset": str(offset), "length": str(length)})
        conn = http.client.HTTPConnection(self.host, self.port, timeout=timeout)
        try:
            conn.request("GET", f"/file?{q}", headers=self._base_headers())
            resp = conn.getresponse()
            hdrs = {k.lower(): v for k, v in resp.getheaders()}
            if resp.status != 200:
                raw = resp.read()
                try:
                    err = json.loads(raw.decode("utf-8", errors="replace"))
                except json.JSONDecodeError:
                    err = {"ok": False, "error": raw.decode("utf-8", errors="replace")}
                err["_http_status"] = resp.status
                if resp.status == 423:
                    err["locked"] = True
                return err

            expected_raw = hdrs.get("content-length")
            expected: Optional[int] = int(expected_raw) if expected_raw is not None else None
            file_size = int(hdrs.get("x-file-size", str(expected if expected is not None else 0)))
            file_offset = int(hdrs.get("x-file-offset", "0"))

            written = 0
            chunks: list[bytes] = []
            read_err: Optional[str] = None
            tmp_path: Optional[Path] = None

            try:
                if local_path:
                    out = Path(local_path)
                    out.parent.mkdir(parents=True, exist_ok=True)
                    tmp_path = out.with_name(out.name + ".part")
                    with tmp_path.open("wb") as fh:
                        while True:
                            buf = resp.read(STREAM_CHUNK)
                            if not buf:
                                break
                            fh.write(buf)
                            written += len(buf)
                else:
                    while True:
                        buf = resp.read(STREAM_CHUNK)
                        if not buf:
                            break
                        chunks.append(buf)
                        written += len(buf)
            except (OSError, http.client.HTTPException) as exc:
                read_err = str(exc)

            if read_err is not None or (expected is not None and written != expected):
                if tmp_path and tmp_path.exists():
                    try:
                        tmp_path.unlink()
                    except OSError:
                        pass
                err_msg = read_err or f"Truncated transfer: received {written} of {expected} bytes"
                return {
                    "ok": False,
                    "truncated": True,
                    "error": err_msg,
                    "remote_path": p,
                    "bytes": written,
                    "expected_bytes": expected,
                    "file_size": file_size,
                    "offset": file_offset,
                    "_http_status": 200,
                }

            if local_path and tmp_path is not None:
                tmp_path.replace(Path(local_path))

            result: Dict[str, Any] = {
                "ok": True,
                "remote_path": p,
                "bytes": written,
                "file_size": file_size,
                "offset": file_offset,
                "_http_status": 200,
            }
            if local_path:
                result["local_path"] = str(Path(local_path).resolve())
            else:
                result["data"] = b"".join(chunks)
            return result
        finally:
            conn.close()

    def attach(self) -> Dict[str, Any]:
        return self._json("POST", "/controller/attach")

    def detach(self) -> Dict[str, Any]:
        return self._json("POST", "/controller/detach")

    def click(self, buttons: str, hold_ms: int = 100, wait_ms: int = 150) -> Dict[str, Any]:
        return self._json(
            "POST",
            "/input/click",
            {"buttons": buttons, "hold_ms": hold_ms, "wait_ms": wait_ms},
            timeout=max(self.timeout, (hold_ms + wait_ms) / 1000.0 + 5.0),
        )

    def state(
        self,
        buttons: str = "",
        lx: int = 0,
        ly: int = 0,
        rx: int = 0,
        ry: int = 0,
        hold_ms: int = 0,
        wait_ms: int = 0,
    ) -> Dict[str, Any]:
        return self._json(
            "POST",
            "/input/state",
            {
                "buttons": buttons,
                "lx": lx,
                "ly": ly,
                "rx": rx,
                "ry": ry,
                "hold_ms": hold_ms,
                "wait_ms": wait_ms,
            },
            timeout=max(self.timeout, (hold_ms + wait_ms) / 1000.0 + 5.0),
        )

    def touch(self, x: int, y: int, hold_ms: int = 100, wait_ms: int = 150) -> Dict[str, Any]:
        return self._json(
            "POST",
            "/input/touch",
            {"x": x, "y": y, "hold_ms": hold_ms, "wait_ms": wait_ms},
        )

    def sequence(self, script: str) -> Dict[str, Any]:
        status, _, data = self._request(
            "POST",
            "/input/sequence",
            body=script.encode("utf-8"),
            content_type="text/plain",
            timeout=60.0,
        )
        parsed = json.loads(data.decode("utf-8", errors="replace"))
        parsed["_http_status"] = status
        return parsed

    def kill_app(self, dismiss: bool = True) -> Dict[str, Any]:
        return self._json("POST", "/app/kill", {"dismiss": 1 if dismiss else 0})

    def close_app(self, timeout_ms: int = 6000) -> Dict[str, Any]:
        return self._json(
            "POST",
            "/app/close",
            {"timeout_ms": timeout_ms},
            timeout=max(self.timeout, timeout_ms / 1000.0 + 10.0),
        )

    def relaunch_app(self, user_select: bool = True, wait_ms: int = 5000, force_kill: bool = False) -> Dict[str, Any]:
        return self._json(
            "POST",
            "/app/relaunch",
            {"user_select": 1 if user_select else 0, "wait_ms": wait_ms, "force_kill": 1 if force_kill else 0},
            timeout=max(self.timeout, wait_ms / 1000.0 + 18.0),
        )

    def upload(
        self,
        local_path: str,
        remote_path: str = "/switch/agent-runner/pending.nro",
        argv: Optional[str] = None,
        launch: bool = False,
    ) -> Dict[str, Any]:
        """Stream a local file (supports 150-256 MiB NROs) to sys-agent POST /upload."""
        p = Path(local_path)
        size = p.stat().st_size
        params: Dict[str, str] = {"path": remote_path}
        if argv:
            params["argv"] = argv
        if launch:
            params["launch"] = "1"
        query = urllib.parse.urlencode(params)

        timeout = max(120.0, size / (200 * 1024))
        conn = http.client.HTTPConnection(self.host, self.port, timeout=timeout)
        try:
            conn.putrequest("POST", f"/upload?{query}")
            for k, v in self._base_headers().items():
                conn.putheader(k, v)
            conn.putheader("Content-Type", "application/octet-stream")
            conn.putheader("Content-Length", str(size))
            conn.endheaders()

            with p.open("rb") as fh:
                while True:
                    chunk = fh.read(262144)
                    if not chunk:
                        break
                    conn.send(chunk)

            resp = conn.getresponse()
            data = resp.read()
            try:
                parsed = json.loads(data.decode("utf-8", errors="replace"))
            except json.JSONDecodeError:
                parsed = {"ok": False, "raw": data.decode("utf-8", errors="replace")}
            parsed["_http_status"] = resp.status
            return parsed
        finally:
            conn.close()

    def push_to_runner(
        self,
        nro_path: Optional[str],
        argv: str = "",
        remote_path: str = "",
        timeout: Optional[float] = None,
    ) -> Tuple[bool, str]:
        """Direct fast streaming TCP NRO2 push to agent-runner.nro (port 28281, up to 256 MiB)."""
        p = Path(nro_path) if nro_path else None
        size = p.stat().st_size if p else 0
        argv_bytes = argv.encode("utf-8")
        path_bytes = remote_path.encode("utf-8")
        hdr = b"NRO2" + struct.pack("<III", size, len(argv_bytes), len(path_bytes))

        eff_timeout = timeout if timeout is not None else max(30.0, size / (200 * 1024))
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.settimeout(eff_timeout)
        try:
            s.connect((self.host, self.runner_port))
            s.sendall(hdr)
            if path_bytes:
                s.sendall(path_bytes)
            if argv_bytes:
                s.sendall(argv_bytes)
            if p:
                with p.open("rb") as fh:
                    while True:
                        chunk = fh.read(262144)
                        if not chunk:
                            break
                        s.sendall(chunk)
            reply = s.recv(256).decode("utf-8", errors="replace").strip()
            return reply.startswith("OK"), reply
        except OSError as exc:
            return False, str(exc)
        finally:
            s.close()

    def _resolve_remote_path(self, nro_path: Optional[str], remote_path: str, remote_dir: str) -> str:
        if remote_path:
            p = remote_path.replace("\\", "/")
            return p if p.startswith("/") else "/" + p
        if remote_dir and nro_path:
            d = remote_dir.replace("\\", "/").rstrip("/")
            if not d.startswith("/"):
                d = "/" + d
            return f"{d}/{Path(nro_path).name}"
        return "/switch/agent-runner/target.nro"

    def _check_foreign_lock(self) -> Optional[Dict[str, Any]]:
        """Query /status before touching agent-runner (port 28281) so locks cannot be bypassed."""
        try:
            st = self.status()
        except OSError:
            return None
        lock_owner = st.get("lock_owner") or ""
        if lock_owner and lock_owner != self.owner:
            return {
                "ok": False,
                "error": "Switch is locked by another agent",
                "lock_owner": lock_owner,
                "lock_remaining_s": st.get("lock_remaining_s", 0),
                "_http_status": 423,
            }
        return None

    def launch_nro(
        self,
        remote_path: str,
        args: str = "",
        kill_first: bool = False,
        user_select: bool = True,
        capture_logs_sec: float = 0.0,
    ) -> Dict[str, Any]:
        """Launch an .nro already on the SD card inside its own directory (e.g. /switch/mygame/mygame.nro)."""
        locked = self._check_foreign_lock()
        if locked is not None:
            return locked

        target = self._resolve_remote_path(None, remote_path, "")
        local_ip = detect_local_ip_for(self.host, self.port)
        full_argv = args.strip()
        if local_ip and "_NXLINK_" not in full_argv:
            full_argv = f"{full_argv} {local_ip}_NXLINK_".strip()

        log_cap: Optional[NxlinkLogCapture] = None
        if capture_logs_sec > 0:
            log_cap = NxlinkLogCapture()
            log_cap.start()

        method = "direct_runner"
        detail: Dict[str, Any] = {}
        launched = False

        if not kill_first:
            ok, reply = self.push_to_runner(None, argv=full_argv, remote_path=target, timeout=5.0)
            if ok:
                launched = True
                detail = {"runner_reply": reply}
                self._arm_watchdog_best_effort()

        if not launched:
            method = "sys_agent_launch"
            res = self._json(
                "POST",
                "/app/launch",
                {"path": target, "argv": full_argv, "user_select": 1 if user_select else 0, "wait_ms": 6000},
                timeout=30.0,
            )
            detail = {"launch": res}
            launched = bool(res.get("ok"))

        logs = ""
        if log_cap:
            time.sleep(capture_logs_sec)
            logs = log_cap.stop()

        return {"ok": launched, "method": method, "remote_path": target, "argv": full_argv, "detail": detail, "logs": logs}

    def deploy_and_run(
        self,
        nro_path: str,
        args: str = "",
        remote_path: str = "",
        remote_dir: str = "",
        kill_first: bool = False,
        user_select: bool = True,
        capture_logs_sec: float = 0.0,
    ) -> Dict[str, Any]:
        """Deploy an .nro into its target directory (supports up to 256 MiB) and launch in Full-RAM mode."""
        locked = self._check_foreign_lock()
        if locked is not None:
            return locked

        target = self._resolve_remote_path(nro_path, remote_path, remote_dir)
        local_ip = detect_local_ip_for(self.host, self.port)
        full_argv = args.strip()
        if local_ip and "_NXLINK_" not in full_argv:
            full_argv = f"{full_argv} {local_ip}_NXLINK_".strip()

        log_cap: Optional[NxlinkLogCapture] = None
        if capture_logs_sec > 0:
            log_cap = NxlinkLogCapture()
            log_cap.start()

        method = "direct_runner"
        detail: Dict[str, Any] = {}

        launched = False
        if not kill_first:
            ok, reply = self.push_to_runner(nro_path, argv=full_argv, remote_path=target)
            if ok:
                launched = True
                detail = {"runner_reply": reply}
                self._arm_watchdog_best_effort()

        if not launched:
            method = "upload_and_relaunch"
            up = self.upload(nro_path, remote_path=target, argv=full_argv, launch=True)
            if not up.get("ok"):
                if log_cap:
                    log_cap.stop()
                return {"ok": False, "method": method, "remote_path": target, "upload": up}
            rel = self.relaunch_app(user_select=user_select, wait_ms=6000)
            detail = {"upload": up, "relaunch": rel}
            launched = bool(rel.get("ok"))

        logs = ""
        if log_cap:
            time.sleep(capture_logs_sec)
            logs = log_cap.stop()

        return {
            "ok": launched,
            "method": method,
            "nro": str(Path(nro_path).resolve()),
            "remote_path": target,
            "argv": full_argv,
            "detail": detail,
            "logs": logs,
        }

    def crashes(self) -> Dict[str, Any]:
        return self._json("GET", "/crashes")

    def latest_crash(self, out_path: Optional[str] = None) -> Tuple[str, str]:
        status, hdrs, data = self._request("GET", "/crash/latest", timeout=60.0)
        if status == 404:
            return "", ""
        if status != 200:
            raise RuntimeError(f"latest_crash failed (HTTP {status}): {data.decode('utf-8', errors='replace')}")
        if out_path:
            Path(out_path).parent.mkdir(parents=True, exist_ok=True)
            Path(out_path).write_bytes(data)
        return hdrs.get("x-crash-path", ""), data.decode("utf-8", errors="replace")


def main() -> int:
    parser = argparse.ArgumentParser(description="Switch Agent CLI v1.3.1")
    parser.add_argument("--host", default=DEFAULT_HOST, help=f"Switch IP (default {DEFAULT_HOST})")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help=f"sys-agent port (default {DEFAULT_PORT})")
    parser.add_argument("--runner-port", type=int, default=DEFAULT_RUNNER_PORT, help="agent-runner port (default 28281)")
    parser.add_argument("--owner", default=DEFAULT_OWNER, help="Agent lock owner (sent via X-Agent-Owner)")

    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("status")
    sub.add_parser("attach")
    sub.add_parser("detach")
    sub.add_parser("crashes")
    sub.add_parser("oc-reset")

    p_wd = sub.add_parser("watchdog")
    p_wd.add_argument("--timeout", type=int, default=None, help="Inactivity timeout in seconds (0=disable, default 900)")
    p_wd.add_argument("--arm", action="store_true", help="Arm the inactivity watchdog")
    p_wd.add_argument("--disarm", action="store_true", help="Disarm the inactivity watchdog")
    p_wd.add_argument("--no-reset-oc", action="store_true", help="Do not reset sys-clk OC on timeout")
    p_wd.add_argument("--persist", action="store_true", help="Persist timeout_s to /config/sys-agent/watchdog.txt")

    p_crash = sub.add_parser("crash")
    p_crash.add_argument("--out", default="", help="Optional local file to save the full crash report")

    p_lock = sub.add_parser("lock")
    p_lock.add_argument("lock_owner", help="Owner identifier (e.g. mygame)")
    p_lock.add_argument("--ttl", type=int, default=1800, help="Lock TTL in seconds (default 1800)")

    p_unlock = sub.add_parser("unlock")
    p_unlock.add_argument("unlock_owner", nargs="?", default=None)
    p_unlock.add_argument("--force", action="store_true")

    p_kill = sub.add_parser("kill")
    p_kill.add_argument("--no-dismiss", action="store_true")

    p_close = sub.add_parser("close")
    p_close.add_argument("--timeout", type=int, default=6000, help="Graceful close timeout ms before force-kill")

    p_shot = sub.add_parser("screenshot")
    p_shot.add_argument("out", help="Output JPEG path")
    p_shot.add_argument("--layer", default="default", choices=["default", "screenshot", "app", "lcd"])

    p_list = sub.add_parser("list")
    p_list.add_argument("remote_dir", help="Remote directory (e.g. /switch/mygame/assets)")

    p_dl = sub.add_parser("download")
    p_dl.add_argument("remote_path", help="Remote file path (e.g. /switch/mygame/latest.log)")
    p_dl.add_argument("local_path", help="Destination path on PC")
    p_dl.add_argument("--offset", type=int, default=0, help="Byte offset (negative = last N bytes)")
    p_dl.add_argument("--length", type=int, default=0, help="Bytes to read (0 = until EOF)")

    p_click = sub.add_parser("click")
    p_click.add_argument("buttons", help="e.g. A, B, HOME, L+R+PLUS")
    p_click.add_argument("--hold", type=int, default=100)
    p_click.add_argument("--wait", type=int, default=150)

    p_touch = sub.add_parser("touch")
    p_touch.add_argument("x", type=int)
    p_touch.add_argument("y", type=int)
    p_touch.add_argument("--hold", type=int, default=100)
    p_touch.add_argument("--wait", type=int, default=150)

    p_rel = sub.add_parser("relaunch")
    p_rel.add_argument("--no-user-select", action="store_true")
    p_rel.add_argument("--wait", type=int, default=5000)

    p_dep = sub.add_parser("deploy")
    p_dep.add_argument("nro", help="Path to compiled .nro (up to 256 MiB)")
    p_dep.add_argument("--dir", dest="remote_dir", default="", help="Target game folder on SD, e.g. /switch/mygame")
    p_dep.add_argument("--remote-path", default="", help="Exact target .nro path on SD")
    p_dep.add_argument("--args", default="", help="Extra CLI args for the NRO")
    p_dep.add_argument("--kill", action="store_true", help="Force kill + relaunch before running")
    p_dep.add_argument("--no-user-select", action="store_true")
    p_dep.add_argument("--logs", type=float, default=0.0, help="Seconds to capture nxlinkStdio logs")

    p_launch = sub.add_parser("launch")
    p_launch.add_argument("remote_path", help="Existing .nro path on SD, e.g. /switch/mygame/mygame.nro")
    p_launch.add_argument("--args", default="")
    p_launch.add_argument("--kill", action="store_true")
    p_launch.add_argument("--no-user-select", action="store_true")
    p_launch.add_argument("--logs", type=float, default=0.0)

    p_up = sub.add_parser("upload")
    p_up.add_argument("local_file", help="Local file to upload")
    p_up.add_argument("remote_path", help="Target path on SD under /switch/ or /config/sys-agent/")

    args = parser.parse_args()
    agent = SwitchAgent(host=args.host, port=args.port, runner_port=args.runner_port, owner=args.owner)

    if args.cmd == "status":
        print(json.dumps(agent.status(), indent=2))
    elif args.cmd == "lock":
        print(json.dumps(agent.lock(args.lock_owner, ttl_s=args.ttl), indent=2))
    elif args.cmd == "unlock":
        print(json.dumps(agent.unlock(args.unlock_owner, force=args.force), indent=2))
    elif args.cmd == "oc-reset":
        print(json.dumps(agent.reset_oc(), indent=2))
    elif args.cmd == "watchdog":
        arm_val = True if args.arm else (False if args.disarm else None)
        reset_oc_val = False if args.no_reset_oc else None
        print(json.dumps(agent.watchdog(timeout_s=args.timeout, arm=arm_val, reset_oc=reset_oc_val, persist=args.persist), indent=2))
    elif args.cmd == "attach":
        print(json.dumps(agent.attach(), indent=2))
    elif args.cmd == "detach":
        print(json.dumps(agent.detach(), indent=2))
    elif args.cmd == "kill":
        print(json.dumps(agent.kill_app(dismiss=not args.no_dismiss), indent=2))
    elif args.cmd == "close":
        print(json.dumps(agent.close_app(timeout_ms=args.timeout), indent=2))
    elif args.cmd == "crashes":
        print(json.dumps(agent.crashes(), indent=2))
    elif args.cmd == "crash":
        path, text = agent.latest_crash(out_path=args.out or None)
        if not path:
            print("No crash reports found.")
        elif args.out:
            print(f"Saved {len(text.encode('utf-8'))} bytes from {path} to {args.out}")
        else:
            print(f"=== {path} ===\n{text}")
    elif args.cmd == "screenshot":
        jpg = agent.screenshot(args.out, layer=args.layer)
        print(f"Saved {len(jpg)} bytes to {args.out}")
    elif args.cmd == "list":
        print(json.dumps(agent.list_dir(args.remote_dir), indent=2))
    elif args.cmd == "download":
        print(json.dumps(agent.download(args.remote_path, args.local_path, offset=args.offset, length=args.length), indent=2))
    elif args.cmd == "click":
        print(json.dumps(agent.click(args.buttons, hold_ms=args.hold, wait_ms=args.wait), indent=2))
    elif args.cmd == "touch":
        print(json.dumps(agent.touch(args.x, args.y, hold_ms=args.hold, wait_ms=args.wait), indent=2))
    elif args.cmd == "relaunch":
        print(json.dumps(agent.relaunch_app(user_select=not args.no_user_select, wait_ms=args.wait), indent=2))
    elif args.cmd == "deploy":
        res = agent.deploy_and_run(
            args.nro,
            args=args.args,
            remote_path=args.remote_path,
            remote_dir=args.remote_dir,
            kill_first=args.kill,
            user_select=not args.no_user_select,
            capture_logs_sec=args.logs,
        )
        print(json.dumps(res, indent=2))
    elif args.cmd == "launch":
        res = agent.launch_nro(
            args.remote_path,
            args=args.args,
            kill_first=args.kill,
            user_select=not args.no_user_select,
            capture_logs_sec=args.logs,
        )
        print(json.dumps(res, indent=2))
    elif args.cmd == "upload":
        print(json.dumps(agent.upload(args.local_file, remote_path=args.remote_path), indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
