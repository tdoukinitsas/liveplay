# LivePlay server

The C++20 server owns audio playback, the active project, hardware routing, users and network control. The desktop client is a controller.

[Build instructions](../docs/DEVELOPMENT.md) · [API reference](https://tdoukinitsas.github.io/liveplay/api/) · [Bus architecture](../docs/BUS_ARCHITECTURE.md) · [Ownership](../docs/OWNERSHIP_MODEL.md)

## Run

From the repository root:

```sh
npm run server:build
npm run server:run -- --port 4480
```

The Windows Release binary is `server/build/Release/liveplay-server.exe`; the default Ninja build produces `server/build/liveplay-server`. Use `--help` for launch syntax.

The standalone server binds to `0.0.0.0:4480` by default. HTTP and WebSocket share that listener; discovery uses UDP 4481. Use `--bind 127.0.0.1` for a local-only listener. Audio requires a usable playback device.

## Data directory

The server writes `liveplay.json`, `users.json`, `outputs.json`, `prefs/`, `logs/` and its crash records to one data directory, chosen by `--data-dir <path>`, then `LIVEPLAY_DATA_DIR`, then the executable's own folder. Two kinds of server use a per-user directory instead: one whose own folder is not writable (the Linux `.deb` under `/opt`, the AppImage, a per-machine Windows install), and one that is part of an installed app, because an update replaces that folder. The first time, it copies any `liveplay.json`, `users.json`, `outputs.json`, `secret.key` and `prefs/` it finds beside the executable. The per-user directories are:

| Platform | Per-user data directory |
|---|---|
| Linux | `$XDG_CONFIG_HOME/liveplay-server`, else `~/.config/liveplay-server` |
| macOS | `~/Library/Application Support/LivePlay Server` |
| Windows | `%APPDATA%\LivePlay Server` |

The chosen directory is logged at startup as `Data directory: …`.

## Boot configuration

Precedence, highest first:

1. Command-line flags.
2. Recognized `LIVEPLAY_*` environment variables.
3. JSON configuration file.
4. Built-in defaults.

The file is selected by `--config <path>`, then `LIVEPLAY_CONFIG`, then `liveplay.json` in the data directory. It is a sparse object with `schema_version: 1`; omit keys to use defaults. Invalid keys/values are logged and ignored at boot.

All current server-config fields require a restart. The settings API distinguishes effective values, stored overrides and their provenance. Its complete field types/ranges live in the [ServerConfig schema](https://tdoukinitsas.github.io/liveplay/api/#schema-serverconfig).

| CLI flag | Environment variable | Default |
|---|---|---|
| `--port`, `-p` | `LIVEPLAY_PORT` | 4480 |
| `--bind`, `-b` | None | `0.0.0.0` |
| `--meter-hz` | `LIVEPLAY_METER_HZ` | 30 |
| `--max-upload-mb` | `LIVEPLAY_MAX_UPLOAD_MB` | 256 MiB |
| `--mix-sample-rate` | `LIVEPLAY_MIX_SAMPLE_RATE` | 48000 Hz |
| `--render-block` | `LIVEPLAY_RENDER_BLOCK` | 256 frames |
| `--ring-blocks` | `LIVEPLAY_RING_BLOCKS` | 6 |
| `--master-channels` | `LIVEPLAY_MASTER_CHANNELS` | 32 |
| `--max-buses` | `LIVEPLAY_MAX_BUSES` | 64 |
| `--master-ceiling-db` | `LIVEPLAY_MASTER_CEILING_DB` | -0.3 dB |
| `--fs-root` (repeatable) | `LIVEPLAY_FS_ROOTS` | No configured roots |
| `--cors-origin` | `LIVEPLAY_CORS_ORIGIN` | `*` |
| `--web-root` | None | None (no UI served) |
| `--verbose`, `-v` | None | false |
| `--lock-server-config` | `LIVEPLAY_LOCK_SERVER_CONFIG` | false |
| `--silent` | None | false |

`--silent` runs the server without a console window and puts an icon in the system tray (the menu bar on macOS) instead. The icon belongs to the server, so it stays while the server runs even after the desktop app quits. Its menu shows the port and PID and has Show console, Open log folder and Stop server. On Windows, Show console brings the real console back (Hide console releases it again). On macOS and Linux it opens the live log in a terminal. On Linux the icon needs `libayatana-appindicator3` (or `libappindicator3`) and a desktop session; without them the server runs headless and logs why. The desktop app passes `--silent` when **Settings → Server → Run the server silently in the system tray** is on, or when the app itself is started with `--silent`.

`--web-root` names a renderer build (`client/.output/public`) for phone remote; the desktop app passes its own. The server serves it only while phone remote is switched on (**Settings → Phone Remote**, state in `remote-access.json` in the data directory): every non-`/api` GET falls back to its `index.html`, and nothing outside the directory is served. While phone remote is on, requests whose Host is not an IP address, `localhost`, one of this machine's names or an allowed host are refused, and a browser on another device needs an account: phone remote cannot be switched on while accounts are off, and if they are switched off later such a browser gets only the renderer's files and the public routes. See the [README](../README.md#phone-remote) and the API reference's `/api/remote` routes.

A request that came through a Cloudflare Tunnel (it carries `Cf-Connecting-Ip` or `Cf-Ray`, or its Host is the tunnel host the desktop app set with `PATCH /api/remote {tunnelHost}`) is served only while accounts are on, and then always needs an account, with or without a web Origin. With accounts off the tunnel answers `/api/health`, `/api/auth/*` status and login, `/api/remote/status` and the renderer's files, so the page can say “set up an account first”, and refuses everything else (403); its WebSocket is refused too. With phone remote off, every tunnel request is refused. To run the server and `cloudflared` without the desktop app, see the [Cloudflare Tunnel guide](../docs/CLOUDFLARE_TUNNEL.md#b-you-run-cloudflared-yourself).

Environment root lists use `;` on Windows and `:` elsewhere. In JSON, `fsRoots` is an array. `lockServerConfig` is a launch/file setting, not an API-writable field; when enabled, it blocks configuration edits even by administrators. It does not lock every other server operation.

Example local-only launch configuration:

```json
{
  "schema_version": 1,
  "bind": "127.0.0.1",
  "meterHz": 30,
  "renderBlock": 256,
  "ringBlocks": 6
}
```

The path guard applies to selected filesystem operations; it is not a comprehensive sandbox for every media reference inside projects. See [audit findings](../docs/API_AUDIT.md).

## Services

| Component | Responsibility |
|---|---|
| `src/main.cpp` | Configuration precedence, startup/shutdown, service wiring and crash resume |
| `audio/engine.cpp` | Render loop, topology snapshots, device output rings and routing |
| `audio/playback_item.cpp` | Decode buffers, cue transport, looping and envelopes |
| `audio/mixer_channel.cpp` | Mixer gain, fades and meters |
| `audio/ltc_generator.cpp` | Per-cue LTC signal |
| `core/project_state.cpp` | Show document, cue/bus materialization and transport coordination |
| `core/output_map.cpp` | Logical output names to physical device channels |
| `core/user_store.cpp` | Accounts, password hashes and signed/API tokens |
| `core/secrets.cpp` | Sealing credentials in show files with the machine's key (`secret.key`); the masking rules are in `secret_headers.hpp` |
| `core/user_prefs.cpp` | Sparse per-user profiles |
| `core/server_config.cpp` | Configuration schema, validation and persisted overrides |
| `core/backup_manager.cpp` | Periodic copies of the saved project |
| `net/control_server.cpp` | HTTP handlers, WebSocket dispatch, events and meters |
| `net/discovery.cpp` | LAN announcements |
| `events/dispatcher.cpp` | Item events: scheduling, and lanes per plugin and per connection |
| `events/plugins/` | OSC, MIDI, HTTP, X Air and LivePlay plugins |
| `meta/` | Metadata and waveform computation |

Dependencies include miniaudio, Crow, TagLib, miniz, libsodium, nlohmann/json, RtMidi and cpp-httplib (Asio arrives with Crow). CMake and the vcpkg manifest specify the actual dependency set.

## Threads and real-time boundaries

| Work | Execution |
|---|---|
| HTTP handlers / control commands | Crow worker threads; ProjectState serializes document access |
| WebSocket state and metering | ControlServer broadcast thread |
| Audio mix | Engine render thread |
| Device consumption | miniaudio callbacks reading output rings |
| File decoding | Playback decode workers |
| Metadata/waveforms | Handler or asynchronous work, depending on endpoint |
| Project backups | BackupManager worker |
| Cue sequencing (end behaviour, markers, delayed advances) | ProjectState sequencer thread |
| Single-item decode after add/update | ProjectState loader thread |
| Item events | Dispatcher scheduler thread, then a lane thread per plugin and per connection in use; a SysEx send has its own thread it can walk away from |
| Event fades on outside gear | `Ramps` threads in the plugins that use them (X Air), plus the X Air plugin's network thread |

Topology changes are constructed on the control side and published as snapshots. DSP parameters publish coefficient sets; filter changes ramp in the render path. Device output callbacks consume buffered samples. Avoid filesystem work, blocking locks and allocation in audio callbacks.

## Project lifecycle

- One project is active per server. Loading/closing changes the shared show for every controller.
- Item UUIDs are document identity; engine cue IDs are runtime identity.
- Relative `mediaPath` resolves against the project folder before an absolute `mediaServerPath` fallback.
- The actual opened/saved file determines `folderPath`; the runtime folder annotation is omitted from the saved document.
- API responses add runtime information such as cue IDs, output bindings and derived target levels.
- The header omits items and buses; paged item reads contain top-level items with nested children.
- Saving writes the document; Save As does not copy audio.
- Backups copy the saved file every 10 minutes into `backups/`, retaining at most 20 backup files in that directory.
- Supported compatibility conversions happen on project load and are reported in the reference's Migration schema. Do not treat obsolete planning documents as a file-format contract.

HTTP, WebSocket, project fields, status codes and payload examples are maintained only in the [API reference](https://tdoukinitsas.github.io/liveplay/api/).
