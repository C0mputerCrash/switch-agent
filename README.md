# switch-agent

Remote control, live screenshots, file transfer, and `.nro` deployment over Wi-Fi for Nintendo Switch (Atmosphère). Built for automated/unattended homebrew testing via CLI or MCP.
Yes, this is 100% vibecoded with Gemini 4 Neon and reviewed and tested by Opus 5.6.

## Components

- **`sys-agent`** (`420000000000007A`, ~2.0 MiB RAM) — Atmosphère sysmodule exposing an HTTP REST API on TCP `:7777`:
  - Virtual Pro Controller & touchscreen input (`hiddbg`)
  - Direct-from-RAM JPEG screenshots (`caps:sc`, no SD writes)
  - Streaming file upload/download (64 KiB chunks, negative tail offsets, HTTP `423` on locked files) & directory listing
  - Graceful app close (`HOME -> X -> A` with hard-kill fallback), hard kill, relaunch, and full crash/fatal log streaming
  - Cooperative multi-agent lock (`POST /lock`, `POST /unlock`, `X-Agent-Owner` header)
  - 15-minute inactivity watchdog: auto-closes abandoned agent test apps, detaches the virtual controller, and resets `sys-clk` overrides / Home Menu OC (`POST /watchdog`, `POST /oc/reset`)
- **`agent-runner`** (`agent-runner.nro`) — Full-RAM `.nro` loader listening on TCP `:28281` (up to 256 MiB NROs). Writes to any target directory under `/switch/` so relative game assets stay intact, sets `CWD` + `argv[0]`, and launches via `envSetNextLoad()` with `_NXLINK_` stdio support.
- **`client/`** — Pure Python 3 stdlib CLI (`switch_agent.py`) and stdio MCP server (`switch_agent_mcp.py`).

## Install

1. Copy `atmosphere/contents/420000000000007A/` and `switch/agent-runner/agent-runner.nro` to your SD card (from Releases or `make`).
2. Create an NSP forwarder for `/switch/agent-runner/agent-runner.nro` (e.g. via Sphaira) and launch it once so it sits in the leftmost Home menu slot with full 3.2 GB RAM.
3. Optional Switch settings for unattended runs: *Users -> Skip Selection Screen: On*, *Sleep Mode -> Auto-Sleep: Never*.

## Usage

```bash
export SWITCH_AGENT_HOST=192.168.1.100

# Status & live screenshot
python client/switch_agent.py status
python client/switch_agent.py screenshot screen.jpg

# Deploy & run an .nro inside its game folder (keeps sibling assets)
python client/switch_agent.py deploy path/to/game.nro --dir /switch/gamexy --logs 5

# Controller & touch
python client/switch_agent.py click A
python client/switch_agent.py click L+R+PLUS --hold 200
python client/switch_agent.py touch 640 360

# Files, logs & crashes
python client/switch_agent.py list /switch/gamexy
python client/switch_agent.py download /switch/gamexy/latest.log tail.log --offset -16384
python client/switch_agent.py crash --out crash.log

# App lifecycle, multi-agent lock & inactivity watchdog (15 min default)
python client/switch_agent.py lock my-agent --ttl 1800
python client/switch_agent.py --owner my-agent close
python client/switch_agent.py unlock my-agent
python client/switch_agent.py watchdog --timeout 7200   # override for long runs (0=disable)
python client/switch_agent.py oc-reset                 # clear sys-clk overrides / Home OC
```

### MCP Server

```json
{
  "mcpServers": {
    "switch-agent": {
      "command": "python",
      "args": ["/path/to/switch-agent/client/switch_agent_mcp.py"],
      "env": {
        "SWITCH_AGENT_HOST": "192.168.1.100",
        "SWITCH_AGENT_OWNER": "my-agent"
      }
    }
  }
}
```

## HTTP API (`:7777`)

| Endpoint | Description |
|---|---|
| `GET /health`, `GET /status` | Health, active PID/Program ID, service flags, lock owner & TTL |
| `GET /screenshot[?layer=default\|screenshot\|app\|lcd]` | Live JPEG from RAM |
| `GET /file?path=...&offset=0&length=0` | Stream file (64 KiB chunks; negative `offset` = tail; `423` if locked) |
| `GET /list?path=...` | Directory listing (`name`, `is_dir`, `size`, `mtime`) |
| `GET /crashes`, `GET /crash/latest` | Crash/fatal log index and untruncated latest log stream |
| `POST /lock`, `POST /unlock` | Acquire/release cooperative lock (`owner`, `ttl_s`) |
| `POST /upload?path=/switch/...[&launch=1&argv=...]` | Stream-upload binary to SD |
| `POST /input/{click,state,touch,sequence}` | Virtual Pro Controller / touch input |
| `POST /controller/{attach,detach}` | Attach/detach virtual controller |
| `POST /app/{close,kill,relaunch,launch}` | Graceful close, hard kill, relaunch, or launch existing `.nro` |
| `POST /watchdog` | Configure/arm/disarm inactivity dead-man's switch (`timeout_s`, `arm`, `reset_oc`, `persist`) |
| `POST /oc/reset` | Clear `sys-clk` temporary overrides and disable Home Menu OC if active |

Mutating `POST` endpoints enforce `X-Agent-Owner` against the active lock (`423 Locked` on mismatch).

## Build

Requires [devkitPro](https://devkitpro.org/) (`devkitA64` + `libnx`):

```bash
make -C sys-agent
make -C agent-runner
```

## License

MIT
