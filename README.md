# LivePlay

![LivePlay main window with the playlist, cart player and mixer side by side while cues play](client/public/screenshots/liveplay_screenshot.jpg)

**LivePlay is a free, open-source audio playback app for live shows.** Build cue lists, trigger sound effects, mix and route audio, and operate a show from the audio computer or another computer on the local network.

**[Download releases](https://github.com/tdoukinitsas/liveplay/releases)** · **[Website](https://tdoukinitsas.github.io/liveplay/)** · **[Report a problem](https://github.com/tdoukinitsas/liveplay/issues)**

## Features

- **Playlist and carts:** nested cue groups, playlist tabs, cart pages of 4 to 64 carts, one-touch buttons, trim points, fades, loops, crossfades and next-cue actions.
- **Show Mode:** a simplified playback view; detachable cart and mixer windows, and any playlist tab or cart page in a window of its own.
- **Mixing:** mono/stereo buses, EQ, gate, compressor, stereo width, pre-fade listening and auxiliary sends.
- **Outputs:** logical output names mapped to channels on one or more audio interfaces.
- **Monitoring:** cue, bus and output meters; loudness targets and a master limiter.
- **Control:** mouse, touch, keyboard, MIDI, HTTP and WebSocket automation.
- **Media:** drag-and-drop import, YouTube audio import, waveform display and LTC timecode output.
- **Remote operation:** a desktop controller connects to a local or remote audio server.
- **Languages:** localized interface with right-to-left support.

## Install

Download the installer matching your platform from [Releases](https://github.com/tdoukinitsas/liveplay/releases).

| Platform | Package |
|---|---|
| Windows x64 | `LivePlay-Setup-<version>.exe` |
| macOS Apple Silicon | `LivePlay-<version>-arm64.dmg` |
| macOS Intel | `LivePlay-<version>.dmg` |
| Linux x64 | AppImage, Debian `.deb`, or RPM `.rpm` |

The desktop package includes the audio server. A local installation does not require a separate server setup.

macOS builds need macOS 13.3 (Ventura) or later.

The repository's packaging does not configure Windows signing; macOS signing is disabled. If an installer is blocked, verify that it came from the project's release page before allowing it. On Windows, SmartScreen may offer **More info → Run anyway**. For a quarantined macOS installation you have verified, run:

```sh
xattr -rd com.apple.quarantine "/Applications/LivePlay.app"
```

See [packaging and signing](SIGNING.md) for contributor details.

## Start a show

1. Launch LivePlay and create a project in a folder for the show.
2. Open **Settings → Hardware Outputs** and map the show's logical outputs to your audio hardware.
3. Import audio or drop files into the playlist.
4. Select a cue and set its trim points, level, fades and end behavior.
5. Assign frequently used cues to cart buttons. Configure keyboard or MIDI controls if needed.
6. Check the output meters and audition through the Preview output.
7. Save the project, then switch to **Show Mode** for playback.

To resize playlist rows without changing the window or playlist width, hover over the playlist and use **Ctrl/Cmd + mouse wheel** or **Ctrl/Cmd + Plus/Minus**. Use **Ctrl/Cmd + 0** to reset to 100%. This scale is saved locally on the current computer.

## Important settings

| Setting | What to check |
|---|---|
| Hardware Outputs | Map **Main Out** to the audience feed and **Preview Out** to headphones. An unmapped Main Out can use the default audio device; an unmapped Preview Out is silent. |
| Audio & Metering / Output target | Select the intended delivery target: EBU R128, Streaming, Radio, Netflix, or Live. This affects target levels and limiting. |
| Playback / Stop All | The project default is a 1-second Stop All fade, with preview also stopped. Individual cue stops use the cue's stop/fade settings. |
| Server | Choose the local server or a remote server address. Server boot configuration edits require a restart. |
| Accounts | On a shared network, create an administrator account and configure access. With authentication disabled, network clients can use administrative operations. |
| Appearance / Keyboard / Control Surfaces | Adjust presentation, the mixer layout, keyboard bindings and MIDI controls for the operator and machine. |

Each Settings pane says who its settings belong to (you, this show, this computer or the server), and every setting has a short description under it. In a cue's Properties panel, descriptions sit behind the ⓘ beside a field's label.

Audio plays on the **server computer**. Remote file dialogs and media paths refer to that computer. Check its audio interface, output mapping and media availability before the show.

## Projects and media

- `.liveplay` stores the show document. Keep its media with it when moving a project.
- Export a `.lpa` archive to transfer a project with media; importing extracts it on the receiving server.
- **Save As does not copy media.** Use archive export/import when you need a portable package.
- The server copies the saved project file into a `backups/` folder every 10 minutes and retains up to 20 backup files. This backs up the saved document, not the audio files or unsaved edits.
- User profiles, hardware output mappings and machine window layouts are stored separately from the project.

## Remote operation

Run the audio server on the computer connected to the sound hardware. In the controller's server settings, select a discovered server or enter `http://<server-host>:4480`.

| Port | Protocol | Purpose |
|---|---|---|
| 4480 | TCP | HTTP control and WebSocket state/meters; configurable |
| 4481 | UDP | LAN discovery, including multicast group `239.255.69.80` |

Allow these through the server computer's firewall when using remote control. Discovery is optional if you enter the address manually. The Windows installer adds firewall rules; macOS/Linux permissions depend on the host configuration.

These interfaces carry control and state, not streamed audio. The server uses plain HTTP/WebSocket; use it on a trusted network. A local-only standalone server can bind to `127.0.0.1`.

### Phone remote

A phone or tablet can run the show from its browser, with no app to install. Phone remote is **off** until it is switched on, on the show computer, under **Settings → Phone Remote**:

1. Set up an account under **Settings → Accounts**, if there is none yet. Phones sign in with it.
2. Switch on **Allow phones and tablets to control this show**. The server must listen on the network (not `127.0.0.1` only).
3. On the phone, scan the QR code or open the address shown (port 4480, same network), and sign in.

Phone remote **only works with accounts**. It cannot be switched on without them, and if accounts are switched off later, phones are disconnected and told to set one up. Switching phone remote off disconnects phones at once. This applies to browsers on other devices; the desktop app, Companion and scripts on the network keep working without an account while accounts are off. While phone remote is on, the server answers only to its IP addresses, its own machine names and the hosts you allow, which shuts out DNS rebinding.

On a phone the window shows one pane at a time, with GO and Stop at the bottom and tabs to switch between the playlist, cart and mixer. The phone's mixer lists each bus as a row with a fader across the screen's width; Preview and Master stay pinned at the bottom. Drag a fader sideways to move it (a vertical swipe scrolls the list instead), move the finger up or down away from it while dragging for finer control (½, ¼, ⅒ speed), or tap the level for ±½, ±1 and ±3 dB steps and 0 dB. In Show Mode the phone's mixer offers only levels, MUTE and PFL; outside Show Mode the level menu also has balance and the way into the channel. Each device keeps its own Show Mode unless **Follow the show's Show Mode** is ticked under Appearance. The page can be added to the home screen. Behind a reverse proxy, add its host name under **Behind a Reverse Proxy → Extra host names**.

#### Away from the venue (Cloudflare Tunnel)

Phones can keep working over mobile data through a [Cloudflare Tunnel](https://developers.cloudflare.com/cloudflare-one/connections/connect-networks/). The show computer connects out to Cloudflare, so no router port is opened. There are two kinds, chosen under **Settings → Phone Remote → Away from the venue**:

- **Quick tunnel**: no Cloudflare account, domain or token. The address is random (`https://….trycloudflare.com`) and changes with every start, so phones scan the new code and sign in again. Cloudflare offers it for testing, without a guarantee that it stays up.
- **My own tunnel and domain**: needs a Cloudflare account with your own domain. The address stays the same, so use this one for shows.

The steps below are for the desktop app on the show computer. For an audio server without the app, such as a rack server, run `cloudflared` yourself. The [Cloudflare Tunnel guide](docs/CLOUDFLARE_TUNNEL.md) covers both ways and troubleshooting.

A quick tunnel needs no setup. For your own tunnel:

1. In the Cloudflare dashboard (**Networking → Tunnels**), create a tunnel with a public host name whose service URL is `http://localhost:4480` (not HTTPS). Only run the tunnel from LivePlay: don't also install the connector the dashboard offers (`cloudflared service install`). If the route points anywhere else, phones get error 502, and Settings says what the dashboard has instead.
2. Choose **My own tunnel and domain**, enter that host name and the tunnel's token, and click **Save**. The address stays the same across restarts.

Then click **Start tunnel**; for your own tunnel it stays greyed out until a host name and token are saved. On first use LivePlay downloads the latest `cloudflared` from Cloudflare's GitHub releases and runs it only if its SHA-256 matches the one published there. Later starts look for a newer version, at most once a day; without internet access to GitHub the copy already on the computer is used. The token is stored encrypted with the computer's keychain. While the tunnel runs, the computer does not sleep; if `cloudflared` stops, it is restarted. It stops when LivePlay quits and starts again with LivePlay.

The tunnel **only works with accounts**: every phone signs in with its account at the tunnel's address. Without accounts the server lets nothing through the tunnel except the sign-in page, which says to set up an account first, and **Start tunnel** stays greyed out. Turning accounts off while the tunnel runs disconnects every phone using it.

To get a phone there, scan the QR code shown next to the running tunnel, or, on the venue Wi-Fi and signed in, tap **Settings → Phone Remote → Continue away from the venue**. Either way the phone signs in there with its account and stays signed in for 30 days, so with your own tunnel a phone set up on Friday still works on Sunday.

## Troubleshooting

| Symptom | Check |
|---|---|
| Connected, but no audio | Cue media exists on the server; cue/bus is not muted; bus reaches a bound hardware output; device is available. |
| No headphone preview | Map Preview Out to headphone channels. Preview is intentionally silent when unbound. |
| Server not discovered | TCP connectivity, UDP 4481 and multicast availability. Try the server address directly. |
| Project opens with missing media | Restore the media folder or use the repair workflow to locate files on the server. |
| Clicks or dropouts | Check the selected device and server logs. Adjust render/ring buffer settings in Server settings and restart. |

When [reporting a problem](https://github.com/tdoukinitsas/liveplay/issues), include the LivePlay version, operating system, audio interface, whether the server is local or remote, reproduction steps and relevant logs. Remove passwords and tokens from logs.

## Developers

[Contributor guide](docs/README.md) · [Build and development](docs/DEVELOPMENT.md) · [Developer API Reference](https://tdoukinitsas.github.io/liveplay/api/) · [API source catalog](docs-site/public/api/reference.json)

LivePlay is licensed under AGPL-3.0-only.
