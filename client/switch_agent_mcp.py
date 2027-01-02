#!/usr/bin/env python3
"""
Pure-stdlib MCP (Model Context Protocol) stdio server for unattended Nintendo Switch testing (v1.3.1).
Exposes controller input, direct-from-RAM JPEG screenshots (as native MCP image blocks),
streaming file download/upload, directory listing, cooperative multi-agent locking,
graceful app close / kill / relaunch, .nro deployment (up to 256 MiB), and full crash reports.

Environment variables:
  SWITCH_AGENT_HOST  (default: 192.168.1.100)
  SWITCH_AGENT_PORT  (default: 7777)
  SWITCH_RUNNER_PORT (default: 28281)
  SWITCH_AGENT_OWNER (default: "")
"""

from __future__ import annotations

import base64
import json
import sys
from typing import Any, Dict, List

from switch_agent import DEFAULT_HOST, DEFAULT_OWNER, DEFAULT_PORT, DEFAULT_RUNNER_PORT, SwitchAgent

TOOLS: List[Dict[str, Any]] = [
    {
        "name": "switch_status",
        "description": "Check Nintendo Switch sys-agent status: running app PID/Program ID, virtual controller state, service health, active lock owner + remaining seconds, and latest crash path.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "switch_lock",
        "description": "Acquire or renew an exclusive cooperative lock on the Switch so parallel AI agents do not interfere (returns HTTP 423 if held by another owner).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "owner": {"type": "string", "description": "Unique agent/project owner name (e.g. 'mygame')."},
                "ttl_s": {"type": "integer", "default": 1800, "description": "Auto-expiry TTL in seconds (default 1800)."},
            },
            "required": ["owner"],
        },
    },
    {
        "name": "switch_unlock",
        "description": "Release the cooperative lock on the Switch.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "owner": {"type": "string", "description": "Lock owner name (defaults to this session's acquired owner)."},
                "force": {"type": "boolean", "default": False, "description": "Force-clear lock even if held by another owner."},
            },
        },
    },
    {
        "name": "switch_screenshot",
        "description": "Capture a live JPEG screenshot directly from the Nintendo Switch framebuffer (RAM, ~100ms, no SD writes) and return it as an image.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "layer": {
                    "type": "string",
                    "enum": ["default", "screenshot", "app", "lcd"],
                    "description": "Display layer stack (default captures games + Home menu + dialogs).",
                },
                "save_path": {
                    "type": "string",
                    "description": "Optional local path to also save the JPEG file.",
                },
            },
        },
    },
    {
        "name": "switch_download_file",
        "description": "Stream-download a file (up to ~100+ MB, 64 KiB chunks) from /switch/, /atmosphere/crash_reports/, or /atmosphere/fatal_reports/. Supports negative offset for tailing the last N bytes and returns HTTP 423 cleanly if locked by a running game.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "remote_path": {"type": "string", "description": "Remote file path (e.g. '/switch/mygame/latest.log')."},
                "local_path": {"type": "string", "default": "", "description": "Local destination path. If omitted and downloaded size <= 64 KiB, returns UTF-8 text inline."},
                "offset": {"type": "integer", "default": 0, "description": "Byte offset (negative = last N bytes, e.g. -8192)."},
                "length": {"type": "integer", "default": 0, "description": "Max bytes to read (0 = until EOF)."},
            },
            "required": ["remote_path"],
        },
    },
    {
        "name": "switch_list_dir",
        "description": "List files and subdirectories under /switch/, /atmosphere/crash_reports/, or /atmosphere/fatal_reports/ with name, is_dir, size, and mtime.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "remote_path": {"type": "string", "description": "Remote directory path (e.g. '/switch/mygame/assets')."},
            },
            "required": ["remote_path"],
        },
    },
    {
        "name": "switch_upload_file",
        "description": "Stream-upload any asset, config, or game file to the Switch SD card under /switch/ or /config/sys-agent/.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "local_path": {"type": "string"},
                "remote_path": {"type": "string", "description": "Destination path under /switch/... (e.g. '/switch/mygame/config.ini')."},
            },
            "required": ["local_path", "remote_path"],
        },
    },
    {
        "name": "switch_click",
        "description": "Press and release one or more buttons on the virtual Pro Controller (e.g. 'A', 'B', 'HOME', 'L+R+PLUS', 'UP', 'DOWN', 'LEFT', 'RIGHT').",
        "inputSchema": {
            "type": "object",
            "properties": {
                "buttons": {"type": "string", "description": "Button name(s) separated by '+' (e.g. 'A', 'PLUS+MINUS', 'HOME')."},
                "hold_ms": {"type": "integer", "default": 100},
                "wait_ms": {"type": "integer", "default": 150},
            },
            "required": ["buttons"],
        },
    },
    {
        "name": "switch_stick",
        "description": "Set left/right analog sticks (-32767..32767) and optional buttons on the virtual Pro Controller.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "buttons": {"type": "string", "default": ""},
                "lx": {"type": "integer", "default": 0},
                "ly": {"type": "integer", "default": 0},
                "rx": {"type": "integer", "default": 0},
                "ry": {"type": "integer", "default": 0},
                "hold_ms": {"type": "integer", "default": 300},
                "wait_ms": {"type": "integer", "default": 100},
            },
        },
    },
    {
        "name": "switch_touch",
        "description": "Tap the Nintendo Switch touchscreen at coordinates (x: 0..1279, y: 0..719).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "x": {"type": "integer"},
                "y": {"type": "integer"},
                "hold_ms": {"type": "integer", "default": 100},
                "wait_ms": {"type": "integer", "default": 150},
            },
            "required": ["x", "y"],
        },
    },
    {
        "name": "switch_sequence",
        "description": "Execute a multi-step input script atomically on the Switch. Lines: 'click <BTN> [hold] [wait]', 'stick <lx> <ly> <rx> <ry> [hold] [wait]', 'touch <x> <y> [hold] [wait]', 'wait <ms>', 'detach'.",
        "inputSchema": {
            "type": "object",
            "properties": {"script": {"type": "string"}},
            "required": ["script"],
        },
    },
    {
        "name": "switch_close_app",
        "description": "Gracefully close the currently running app via HOME -> X -> A, waiting up to timeout_ms for clean exit (flushing saves/logs) before falling back to hard kill.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "timeout_ms": {"type": "integer", "default": 6000},
            },
        },
    },
    {
        "name": "switch_kill_app",
        "description": "Immediately terminate the currently running foreground Nintendo Switch game or homebrew application (auto-dismisses the closed dialog).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "dismiss": {"type": "boolean", "default": True},
            },
        },
    },
    {
        "name": "switch_relaunch_app",
        "description": "Kill the running app (if any) and launch the leftmost icon in the Home menu (agent-runner forwarder or game).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "user_select": {"type": "boolean", "default": True},
                "wait_ms": {"type": "integer", "default": 5000},
            },
        },
    },
    {
        "name": "switch_deploy_and_run",
        "description": "Deploy a compiled .nro (up to 256 MiB) into its target game folder on the Switch SD card (e.g. remote_dir='/switch/mygame' so sibling ROM/asset files are found via CWD and argv[0]) and launch it in Full-RAM mode.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "nro_path": {"type": "string", "description": "Local path to the compiled .nro binary."},
                "remote_dir": {"type": "string", "default": "", "description": "Target game folder on SD card (e.g. '/switch/mygame'). Keeps sibling game assets intact and sets CWD."},
                "remote_path": {"type": "string", "default": "", "description": "Exact target .nro path on SD card (e.g. '/switch/mygame/mygame.nro'). Overrides remote_dir."},
                "args": {"type": "string", "default": "", "description": "Optional CLI arguments for the .nro."},
                "kill_first": {"type": "boolean", "default": False, "description": "Force kill + relaunch instead of trying fast push first."},
                "user_select": {"type": "boolean", "default": True},
                "capture_logs_sec": {"type": "number", "default": 0.0, "description": "Seconds to capture nxlinkStdio stdout/stderr after launch."},
            },
            "required": ["nro_path"],
        },
    },
    {
        "name": "switch_launch_nro",
        "description": "Launch an .nro that is already on the Switch SD card (e.g. '/switch/mygame/mygame.nro') in Full-RAM mode with CWD set to its directory.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "remote_path": {"type": "string", "description": "Path on SD card under /switch/ (e.g. '/switch/mygame/mygame.nro')."},
                "args": {"type": "string", "default": ""},
                "kill_first": {"type": "boolean", "default": False},
                "user_select": {"type": "boolean", "default": True},
                "capture_logs_sec": {"type": "number", "default": 0.0},
            },
            "required": ["remote_path"],
        },
    },
    {
        "name": "switch_crashes",
        "description": "List all Atmosphère crash and fatal report logs with path, name, size, and mtime.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "switch_latest_crash",
        "description": "Retrieve the complete (untruncated) most recent Atmosphère crash or fatal report log from the Switch SD card.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "save_path": {"type": "string", "default": "", "description": "Optional local path to also write the full log."},
            },
        },
    },
    {
        "name": "switch_detach_controller",
        "description": "Detach the virtual Pro Controller so physical Joy-Cons/controllers behave normally.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "switch_watchdog",
        "description": "Configure, arm, or disarm sys-agent's inactivity dead-man's switch (default 900s / 15 min: auto-closes abandoned test app, detaches virtual controller, and resets sys-clk OC).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "timeout_s": {"type": "integer", "description": "Inactivity timeout in seconds (0 disables, 30..86400, default 900)."},
                "arm": {"type": "boolean", "description": "Explicitly arm (true) or disarm (false) the watchdog."},
                "reset_oc": {"type": "boolean", "description": "Whether to clear sys-clk overrides / Home Menu OC when triggered (default true)."},
                "persist": {"type": "boolean", "default": False, "description": "Persist timeout_s to /config/sys-agent/watchdog.txt."},
            },
        },
    },
    {
        "name": "switch_reset_oc",
        "description": "Clear temporary sys-clk CPU/GPU/MEM overrides and disable sys-clk if OC is still active in the Home Menu.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "check_home": {"type": "boolean", "default": True},
            },
        },
    },
]


def send_msg(obj: Dict[str, Any]) -> None:
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


def handle_tool(agent: SwitchAgent, name: str, args: Dict[str, Any]) -> Dict[str, Any]:
    try:
        if name == "switch_status":
            return {"content": [{"type": "text", "text": json.dumps(agent.status(), indent=2)}]}
        if name == "switch_lock":
            res = agent.lock(args["owner"], ttl_s=int(args.get("ttl_s", 1800)))
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_unlock":
            res = agent.unlock(args.get("owner"), force=bool(args.get("force", False)))
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_screenshot":
            jpg = agent.screenshot(out_path=args.get("save_path"), layer=args.get("layer", "default"))
            b64 = base64.b64encode(jpg).decode("ascii")
            return {
                "content": [
                    {"type": "image", "data": b64, "mimeType": "image/jpeg"},
                    {"type": "text", "text": f"Captured {len(jpg)} bytes JPEG screenshot."},
                ]
            }
        if name == "switch_download_file":
            local_path = args.get("local_path") or None
            res = agent.download(
                args["remote_path"],
                local_path=local_path,
                offset=int(args.get("offset", 0)),
                length=int(args.get("length", 0)),
            )
            if not local_path and res.get("ok") and "data" in res:
                raw: bytes = res.pop("data")
                if len(raw) <= 65536:
                    res["text"] = raw.decode("utf-8", errors="replace")
                else:
                    res["note"] = "Payload > 64 KiB; pass local_path to save binary/large files to disk."
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_list_dir":
            return {"content": [{"type": "text", "text": json.dumps(agent.list_dir(args["remote_path"]), indent=2)}]}
        if name == "switch_upload_file":
            res = agent.upload(args["local_path"], remote_path=args["remote_path"])
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_click":
            res = agent.click(args["buttons"], int(args.get("hold_ms", 100)), int(args.get("wait_ms", 150)))
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_stick":
            res = agent.state(
                buttons=args.get("buttons", ""),
                lx=int(args.get("lx", 0)),
                ly=int(args.get("ly", 0)),
                rx=int(args.get("rx", 0)),
                ry=int(args.get("ry", 0)),
                hold_ms=int(args.get("hold_ms", 300)),
                wait_ms=int(args.get("wait_ms", 100)),
            )
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_touch":
            res = agent.touch(int(args["x"]), int(args["y"]), int(args.get("hold_ms", 100)), int(args.get("wait_ms", 150)))
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_sequence":
            res = agent.sequence(args["script"])
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_close_app":
            res = agent.close_app(timeout_ms=int(args.get("timeout_ms", 6000)))
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_kill_app":
            res = agent.kill_app(dismiss=bool(args.get("dismiss", True)))
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_relaunch_app":
            res = agent.relaunch_app(bool(args.get("user_select", True)), int(args.get("wait_ms", 5000)))
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_deploy_and_run":
            res = agent.deploy_and_run(
                args["nro_path"],
                args=args.get("args", ""),
                remote_path=args.get("remote_path", ""),
                remote_dir=args.get("remote_dir", ""),
                kill_first=bool(args.get("kill_first", False)),
                user_select=bool(args.get("user_select", True)),
                capture_logs_sec=float(args.get("capture_logs_sec", 0.0)),
            )
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_launch_nro":
            res = agent.launch_nro(
                args["remote_path"],
                args=args.get("args", ""),
                kill_first=bool(args.get("kill_first", False)),
                user_select=bool(args.get("user_select", True)),
                capture_logs_sec=float(args.get("capture_logs_sec", 0.0)),
            )
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_crashes":
            return {"content": [{"type": "text", "text": json.dumps(agent.crashes(), indent=2)}]}
        if name == "switch_latest_crash":
            path, text = agent.latest_crash(out_path=args.get("save_path") or None)
            out = f"Path: {path}\n\n{text}" if path else "No crash reports found."
            return {"content": [{"type": "text", "text": out}]}
        if name == "switch_detach_controller":
            return {"content": [{"type": "text", "text": json.dumps(agent.detach(), indent=2)}]}
        if name == "switch_watchdog":
            res = agent.watchdog(
                timeout_s=int(args["timeout_s"]) if "timeout_s" in args and args["timeout_s"] is not None else None,
                arm=bool(args["arm"]) if "arm" in args and args["arm"] is not None else None,
                reset_oc=bool(args["reset_oc"]) if "reset_oc" in args and args["reset_oc"] is not None else None,
                persist=bool(args.get("persist", False)),
            )
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        if name == "switch_reset_oc":
            res = agent.reset_oc(check_home=bool(args.get("check_home", True)))
            return {"content": [{"type": "text", "text": json.dumps(res, indent=2)}]}
        return {"isError": True, "content": [{"type": "text", "text": f"Unknown tool: {name}"}]}
    except Exception as exc:
        return {"isError": True, "content": [{"type": "text", "text": f"Error: {exc}"}]}


def main() -> None:
    agent = SwitchAgent(
        host=DEFAULT_HOST,
        port=DEFAULT_PORT,
        runner_port=DEFAULT_RUNNER_PORT,
        owner=DEFAULT_OWNER,
    )

    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            req = json.loads(line)
        except json.JSONDecodeError:
            continue

        req_id = req.get("id")
        method = req.get("method", "")

        if method == "initialize":
            send_msg(
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {
                        "protocolVersion": "2024-11-05",
                        "capabilities": {"tools": {}},
                        "serverInfo": {"name": "switch-agent", "version": "1.3.1"},
                    },
                }
            )
        elif method == "notifications/initialized":
            continue
        elif method == "tools/list":
            send_msg({"jsonrpc": "2.0", "id": req_id, "result": {"tools": TOOLS}})
        elif method == "tools/call":
            params = req.get("params", {})
            result = handle_tool(agent, params.get("name", ""), params.get("arguments") or {})
            send_msg({"jsonrpc": "2.0", "id": req_id, "result": result})
        elif req_id is not None:
            send_msg(
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "error": {"code": -32601, "message": f"Method not found: {method}"},
                }
            )


if __name__ == "__main__":
    main()
