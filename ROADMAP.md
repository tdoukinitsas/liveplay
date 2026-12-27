# LivePlay Roadmap

This is the plan for LivePlay after 2.6.0. It covers the 2.6.x bug-fix releases and the feature releases 2.7 to 2.10. Version 3 only holds video playback for now.

The plan comes from the open issues and discussions on GitHub, and from the proposal in [#97](https://github.com/tdoukinitsas/liveplay/issues/97). Release contents can still move between versions as work is scoped and contributors pick things up.

**Key**

- `[x]` already in LivePlay (2.6.0 or earlier)
- `[~]` partly in LivePlay. The note says what exists and what is still to do.
- `[ ]` not started

Links like [#99](https://github.com/tdoukinitsas/liveplay/issues/99) point to the issue, pull request or discussion where the idea came from.

---

## 2.6.x: bug fixes

2.6.1 fixes the bugs below. Any other small bugs reported against 2.6 go into 2.6.x releases as they come in.

- [x] **MIDI settings aren't saved** ([#99](https://github.com/tdoukinitsas/liveplay/issues/99))
  - Choosing a MIDI device failed with "An object could not be cloned", so nothing was saved. It was reported on Linux and affected every platform.
- [x] **Wrong icon on `.liveplay` and `.lpa` files on Linux** ([#98](https://github.com/tdoukinitsas/liveplay/issues/98))
  - Windows showed a blank icon for the same files.
- [x] **Outputs of a multichannel device play on the wrong channels** ([#107](https://github.com/tdoukinitsas/liveplay/issues/107))
- [x] **An output that is unplugged stays silent when it returns**, and stops every other output if it was the main one.
- [x] **Cues stay at the duck level** after overlapping pads, a pad pressed twice or Stop All.
- [x] **Accounts, output settings and preferences are lost in an update** on macOS and on Windows installs for one user.
- [x] **LivePlay Server doesn't open from Finder on macOS**, and its icon sits at the edge of the disk image window.

Known and still to do:

- [ ] A MIDI interface used for events stays silent after it is replugged on Linux and macOS, until the server restarts.
- [ ] An output that is missing when a show opens isn't picked up when it is plugged in later.
- [ ] A looping MP3 whose in-point is more than about 40 seconds into the file can cause a short dropout each time it loops.

---

## 2.7: new cue types, playback and a new UI

### New cue types

Today a cue is either an audio item or a group. Events can only be attached to audio items. The project data already has a placeholder for an `action` type, but nothing implements it yet.

- [ ] **Action cue**
  - A cue that runs one event on its own, with no audio.
  - It can use any event plugin: OSC, MIDI, HTTP, Behringer X Air or the built-in LivePlay actions.
  - It replaces the built-in actions people currently use as stand-ins, such as stop all, stop with a fade and bus level changes.
  - MIDI notes and messages are sent with Action cues, not a separate MIDI cue type.
  - It needs a **Fade** action to fade a cue or a bus, which doesn't exist yet.
  - [x] Already in place: the event plugins (OSC, MIDI, HTTP, X Air, LivePlay) and the per-item event editor.
- [ ] **Wait cue**
  - Plays like a silent clip of a set length, so it holds a playlist or group the way an audio cue would.
- [ ] **Timecode cue**
  - Plays LTC timecode on the project's LTC output for a set length, from a set start time.
  - It is only offered when the project has an LTC output turned on.
  - [x] Already in place: the LTC generator (SMPTE 12M at 24, 25, 29.97 DF/NDF and 30 fps), per-item LTC on audio cues, and the project LTC output setting.

### Loops

- [~] **More loop options**
  - [x] Already in place: loop the whole item between its in and out points, with an optional crossfade.
  - [ ] Several loop regions per cue.
  - [ ] Import WAV and AIFF markers as loop regions.
  - [ ] Loop a set number of times or forever.
  - [ ] Choose a seamless or crossfaded join at each loop point.
  - [ ] Leave the loop at the next loop point, or straight away with a fade.
  - [ ] Start another cue when the loop ends.

### Speed and pitch

- [ ] **Speed and pitch** ([#75](https://github.com/tdoukinitsas/liveplay/issues/75))
  - Speed up or slow down with the pitch following.
  - Change speed and keep the pitch (time stretch).
  - Change pitch and keep the speed, in semitones and cents.
  - Draw speed and pitch changes over time (automation).
- [ ] **BPM detection and beat markers**
  - Work out the tempo when the waveform is generated.
  - Loop points and transitions can snap to beats.
  - Tracks can be matched or aligned to a tempo.

### DJ-style mixing ([#95](https://github.com/tdoukinitsas/liveplay/issues/95))

- [ ] **Beat-matched transitions between tracks**
  - Builds on BPM detection and speed changes.
  - Probably set up as an end behaviour, with a transition editor (a panel or a dialog) showing both tracks.
  - The transition curves cover volume, low-pass and high-pass filters, and tempo for tracks with different BPMs. Delay, loop and similar effects can come later.
  - It should feel familiar to people coming from Traktor, Serato or VirtualDJ.
  - Needs mock-ups and discussion before building starts.

### Synchronised playback

- [ ] **Sample-accurate start for groups that play all their items at once**
  - Today each item in the group is started one after another, so they don't start on exactly the same sample.
  - All the items should start on the same audio frame.

### OSC control

- [~] **OSC in and out** ([#96](https://github.com/tdoukinitsas/liveplay/issues/96))
  - [x] Already in place: sending OSC messages from events, and Behringer X Air control.
  - [ ] Control LivePlay with incoming OSC: transport, cues, carts and levels.
  - [ ] Send state back over OSC so controllers can show it.
  - aspinwalld is working on this, with an RFC to follow.

### Automation

- [~] **More automated parameters**
  - [x] Already in place: volume automation on audio items.
  - [ ] Pan.
  - [ ] Low-pass and high-pass filters.
  - [ ] Speed and pitch.
  - [ ] Bus and DSP settings, which events can only change in steps today.

### YouTube import

- [ ] **Paste a YouTube link** ([discussion #102](https://github.com/tdoukinitsas/liveplay/discussions/102))
  - The import dialog only searches today. Pasting a video link into it should go straight to that video.

### Interface: scaling and layout ([#105](https://github.com/tdoukinitsas/liveplay/issues/105))

The screenshots in #105 are a starting point. We aren't copying them exactly. All of this work also goes into the Chassis design system and the LivePlay UI library in Figma.

- [ ] **Adjustable sizes**
  - Panels and controls can change width and height.
  - The interface text size can be changed.
- [ ] **Window title bar**
  - Move the File menu and the toggle switches into the window title bar, next to the app icon and title.
- [ ] **Header bar**
  - Keep the bar with the show title and buttons.
  - Remove the app icon from it, since the icon is now in the title bar.
- [ ] **Settings**
  - Settings stays a full window of its own, not a drawer.
- [ ] **Tabs on the side**
  - Playlist tabs move to the side of the window.
- [ ] **Mixer faders**
  - The mixer channel level control looks more like a fader on a physical desk than a round knob.
  - It follows the Chassis design system.
- [ ] **Works on phones and tablets**
  - Use the phone and tablet layout from [PR #103](https://github.com/tdoukinitsas/liveplay/pull/103) so the same interface works on small touch screens.
  - The remote access parts of that pull request are replaced by the 2.8 plan below.

### Ownership model ([discussion #54](https://github.com/tdoukinitsas/liveplay/discussions/54), [docs/OWNERSHIP_MODEL.md](docs/OWNERSHIP_MODEL.md))

- [~] **Finish the ownership model and close the discussion**
  - [x] Already in place: most settings belong to the server, the user or the project. The rest are stored per machine.
  - [ ] Move MIDI control from the client to the server. MIDI settings are stored per machine today.
  - [ ] Review the settings that are still stored per machine and move any that affect the show.
  - [ ] Update [docs/OWNERSHIP_MODEL.md](docs/OWNERSHIP_MODEL.md) and close the discussion.

---

## 2.8: audio engine and remote access

### Mixer and audio engine

Already in place: bus EQ, filters, gate, compressor and stereo width, plus a master limiter, sends, listening (PFL), meters and a spectrum view.

- [ ] **Mixer snapshots**
  - Save and recall mixer settings.
  - Choose which settings each snapshot covers, with presets for common choices.
  - Fade between snapshots over a set time.
  - Mark channels as safe so a recall doesn't change them.
- [ ] **Buses with more than two channels**
  - Buses wider than stereo, with downmix settings.
- [ ] **Copy and paste mixer settings**
  - Copy and paste channel and DSP settings.
  - Smart paste applies only the settings that make sense on the target.
- [ ] **Test signals**
  - Pink noise.
  - A tone at 1 kHz or a chosen frequency, including sweeps.
- [ ] **Output delay**
  - A simple delay in milliseconds or frames to line outputs up.
  - Delay groups to compensate for processing delay inside the engine.
- [ ] **Sidechain**
  - The gate and compressor can be triggered by another bus.
- [ ] **More media formats**
  - Today LivePlay plays WAV, AIFF, FLAC and MP3.
  - Add other formats where licensing allows.

### Web remote

- [ ] **Join code**
  - When remote access is turned on for a server, the server shows a join code made of capital letters and digits, for example `XHF4-SD45-45DH`.
  - The code is shown in every connected client and printed to the server's console output.
- [ ] **Join page**
  - Anyone with the code goes to `https://tdoukinitsas.github.io/liveplay/remote/<code>`, for example `…/remote/xhf4-sd45-45dh`, and signs in with a username and password to control the show.
- [ ] **Accounts are required**
  - Remote access can't be turned on unless at least one user account exists.
  - [x] Already in place: server user accounts (passwords stored with Argon2id), sign-in tokens, and the Operator and Admin roles.
- [ ] **Same interface in the browser**
  - The browser runs the same interface as the desktop app, using the 2.7 phone and tablet layout.
  - The server code in [PR #103](https://github.com/tdoukinitsas/liveplay/pull/103) can be reused: serving the interface, letting it run in a plain browser, and checking which addresses the server answers to.

**How the browser connects**

The goal is a direct connection from the join page to the server over the internet, without registering a domain name. Two things get in the way:

- A page loaded over `https://` can only open secure connections. A plain `http://` or `ws://` server is blocked.
- Most show computers sit behind a router, so nothing on the internet can reach them unless a port is forwarded.

The options:

- [ ] **WebRTC data channel (preferred)**
  - The browser and the server connect directly and encrypted, with no certificate, no domain name and usually no port forwarding.
  - In the C++ server, [libdatachannel](https://github.com/paullouisageneau/libdatachannel) provides the WebRTC side. The existing REST and WebSocket API runs over the data channel.
  - A free public STUN server lets each side find its public address.
  - A small matchmaking service turns the join code into a connection. The join code is the room name.
  - The service only passes the two setup messages. Show traffic doesn't go through it.
  - The matchmaking service can run on the Cloudflare Workers free plan at a free `*.workers.dev` address, using Durable Objects for the WebSocket rooms. Public matchmaking relays (Nostr, MQTT or WebTorrent trackers, as the Trystero library uses) are another option.
  - Seal the setup messages with a key made from the join code, so the matchmaking service can't sit in the middle of the connection.
  - Some strict networks block direct connections, so traffic falls back to a relay (TURN). In those cases the connection isn't direct.
- [ ] **Certificate for the server's IP address**
  - Let's Encrypt now issues certificates for IP addresses. They last six days, so the server would renew them itself.
  - The page then connects to `wss://<public IP>:<port>` directly, with no relay of any kind.
  - Needs a forwarded port and a fixed public IP. It won't work behind carrier-grade NAT (shared IPs common on mobile and some home connections) or most venue networks.
  - The join code still needs a lookup to find the server's address.
- [ ] **WebTransport with a pinned certificate**
  - The page can trust a self-signed certificate if it knows the certificate's hash.
  - Needs a forwarded UDP port and an HTTP/3 stack in the server.
  - Safari support is unclear, so this isn't the first choice.
- **Not suitable**
  - Self-signed certificates: every browser shows a warning first.
  - Tunnel services (Cloudflare quick tunnels, Tailscale Funnel, ngrok): they relay all the traffic rather than connecting directly.

**Join page**

- GitHub Pages can't route `/remote/<code>` to one page. Either use a `404.html` redirect, or put the code after a `#` in the address.
- The join page has to work with servers running older versions. It could load the interface version that matches the server after connecting.

**Code security**

- Remote access needs a username and password on top of the code.
- Rate-limit sign-in attempts.
- Allow a code to be revoked and replaced.
- Decide whether a code expires.
- Agree on the exact code length. The example above has 12 characters, which is harder to guess than 8.

### Remote pane for mixing desks ([#104](https://github.com/tdoukinitsas/liveplay/issues/104))

- [ ] **Remote pane**
  - xcojonny's touch-first action buttons and live faders for Behringer X Air, X32 and other OSC desks.
  - It adds a new `levels` capability for event plugins, plus remote-control REST routes and WebSocket messages.
  - A pull request is expected after Christmas.
  - It should line up with OSC input (2.7) and the web remote (above), so it works from a phone too.
  - [x] Already in place: the X Air and OSC event plugins and per-show connections.

### If there is time

- [ ] **Live input tracks** ([discussion #101](https://github.com/tdoukinitsas/liveplay/discussions/101))
  - Bring microphones, line inputs or virtual audio devices into LivePlay as tracks or bus sources.
  - This also lets LivePlay duck audio from other apps, such as Spotify, routed in through a virtual audio device.

---

## 2.9: infrastructure, an MCP server and scheduling

- [~] **Pre-show check**
  - [x] Already in place: the missing-media check with folder relink.
  - [ ] One check when a show opens that lists every possible problem: media, outputs, devices, connections and so on.
- [~] **Logging**
  - [x] Already in place: the server log file and crash reports.
  - [ ] Clearer logs for operators.
  - [ ] More detailed logs for developers.
  - [ ] One-click export of logs to attach to a bug report.
  - [ ] As-played logs in common formats, for compliance.
- [ ] **Shared AI-agent instructions in the repo**
  - The project guidance for AI coding agents lives in one place.
- [ ] **MCP server**
  - Lets AI assistants edit playlists, devices and automation through the Model Context Protocol (MCP).
  - Playback control is off by default and only works when the operator turns it on.
  - Uses the server's accounts and permissions.
- [ ] **Scheduled playback** ([#79](https://github.com/tdoukinitsas/liveplay/issues/79))
  - Start or stop an item at a set time and date, or repeat it on chosen days.
  - Runs on the server, so it keeps working when no client is open.
  - Today this needs a Companion time-of-day trigger.

---

## 2.10: plugin effects

- [ ] **VST3 and Audio Unit (AU) effects**
  - Host effect plugins on buses, with their own plugin windows.
  - Plugin settings are saved in the show file.

---

## Needs discussion

These need agreeing before they get a release.

- **Control surfaces follow the cart page** (2.8 or 2.9; [discussion #100](https://github.com/tdoukinitsas/liveplay/discussions/100))
  - Pads fire the cart page that is showing.
  - New Page up and Page down actions for carts and playlists.
  - Map up to 64 slots.
  - To decide: which window a control surface follows once several cart windows can be open.
  - To decide: how this fits with OSC control from 2.7.
- **Hide the menu bar in fullscreen** (probably 2.7; [discussion #8](https://github.com/tdoukinitsas/liveplay/discussions/8))
  - The 2.7 title-bar redesign moves the File menu into the title bar, which might already cover this.
  - Agree what fullscreen should show once that's done.

---

## Version 3

- [ ] **Video playback** ([#75](https://github.com/tdoukinitsas/liveplay/issues/75))
  - Play video to an external screen.
  - The audio engine handles audio only, so this needs new engine work and new interface design.

---

## Done (2.0 to 2.6)

These requests are already in LivePlay and are listed so they don't come back onto the roadmap.

- [x] Crossfade between items ([#1](https://github.com/tdoukinitsas/liveplay/issues/1))
- [x] Several sound cards, ASIO, routing to outputs, and a preview output ([#4](https://github.com/tdoukinitsas/liveplay/issues/4), [discussion #8](https://github.com/tdoukinitsas/liveplay/discussions/8))
- [x] LTC timecode generator ([#4](https://github.com/tdoukinitsas/liveplay/issues/4))
- [x] Keyboard shortcuts you can change ([#9](https://github.com/tdoukinitsas/liveplay/issues/9))
- [x] Separate C++ audio server and client ([#14](https://github.com/tdoukinitsas/liveplay/issues/14))
- [x] Auto-advance to the next item ([#17](https://github.com/tdoukinitsas/liveplay/issues/17), [#28](https://github.com/tdoukinitsas/liveplay/issues/28))
- [x] Delay before the next cue ([discussion #8](https://github.com/tdoukinitsas/liveplay/discussions/8))
- [x] Fade-out also used when a cue is stopped by hand ([#19](https://github.com/tdoukinitsas/liveplay/issues/19))
- [x] Fades longer than 10 seconds ([#56](https://github.com/tdoukinitsas/liveplay/issues/56))
- [x] Ducking set per item, and its timing ([discussion #8](https://github.com/tdoukinitsas/liveplay/discussions/8), [#78](https://github.com/tdoukinitsas/liveplay/issues/78))
- [x] Stop fade time ([#85](https://github.com/tdoukinitsas/liveplay/issues/85))
- [x] Volume envelopes ([discussion #8](https://github.com/tdoukinitsas/liveplay/discussions/8))
- [x] Cart player in its own window ([discussion #8](https://github.com/tdoukinitsas/liveplay/discussions/8))
- [x] Show Mode for touch screens, and confirmation before deleting ([discussion #24](https://github.com/tdoukinitsas/liveplay/discussions/24))
- [x] Bitfocus Companion module ([discussion #29](https://github.com/tdoukinitsas/liveplay/discussions/29), [#69](https://github.com/tdoukinitsas/liveplay/issues/69))
- [x] Mixer, buses and DSP ([#58](https://github.com/tdoukinitsas/liveplay/issues/58))
- [x] Total time left on a group or playlist ([discussion #61](https://github.com/tdoukinitsas/liveplay/discussions/61), [#63](https://github.com/tdoukinitsas/liveplay/issues/63))
- [x] Start a playlist from a cart ([discussion #61](https://github.com/tdoukinitsas/liveplay/discussions/61))
- [x] Cart pages and grid sizes ([#74](https://github.com/tdoukinitsas/liveplay/issues/74))
- [x] Server configuration file read at startup ([#46](https://github.com/tdoukinitsas/liveplay/issues/46))
- [x] Multi-channel audio and multi-channel waveforms ([#36](https://github.com/tdoukinitsas/liveplay/issues/36), [#47](https://github.com/tdoukinitsas/liveplay/issues/47))
- [x] Events that send signals to lighting software and other devices ([#84](https://github.com/tdoukinitsas/liveplay/issues/84))
- [x] Stop Current hotkey ([#87](https://github.com/tdoukinitsas/liveplay/issues/87))
- [x] Smaller window sizes ([#88](https://github.com/tdoukinitsas/liveplay/issues/88), [#91](https://github.com/tdoukinitsas/liveplay/issues/91))
- [x] Relink files after they are moved ([#80](https://github.com/tdoukinitsas/liveplay/issues/80))
- [x] Files with the same name no longer overwrite each other ([#92](https://github.com/tdoukinitsas/liveplay/issues/92))
- [x] Open `.liveplay` and `.lpa` files from Linux file managers ([discussion #83](https://github.com/tdoukinitsas/liveplay/discussions/83))
- [x] Fixed the server crash on macOS 15 and the wrong server in the Intel macOS build ([#81](https://github.com/tdoukinitsas/liveplay/issues/81), [#82](https://github.com/tdoukinitsas/liveplay/issues/82))
