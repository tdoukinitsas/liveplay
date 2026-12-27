# LivePlay client

The desktop client uses Electron, Nuxt 4 and Vue 3. It sends commands to the audio server and renders its state. Audio processing runs in the server.

[Development commands](../docs/DEVELOPMENT.md) · [Ownership guide](../docs/OWNERSHIP_MODEL.md) · [API reference](https://tdoukinitsas.github.io/liveplay/api/)

## Process boundaries

| Process | Responsibility |
|---|---|
| Nuxt renderer (`app/`) | Playlist, carts, properties, mixer, settings and meters |
| Electron main (`electron/main.js`) | Windows, native dialogs, local server lifecycle, filesystem integrations, media import and updates |
| Preload (`electron/preload.js`) | Explicit IPC bridge exposed to the renderer |
| Audio server | Playback, project authority, buses, output devices and network synchronization |

The desktop app can start/use a bundled local server or connect to a remote server. Local/remote selection and server address are machine settings.

The same renderer also runs in a plain browser for phone remote, served by the audio server. There is no `electronAPI` there (`IN_BROWSER` in `useLiveplayServer.ts`): the server is the page's own address, the browser signs in with an account (on a server without accounts the login screen says to set one up), YouTube import is hidden, and the connection-lost dialog reloads the page instead of restarting and has no Exit. On a small touch screen `useCompactLayout.ts` puts `is-compact` on `<html>` and the workspace shows one pane at a time, and the mixer renders `MixerPhoneRow` rows with a horizontal `PhoneFader` instead of strips (in Show Mode without add bus, outputs, pan and channel edit); key compact styles on `html.is-compact .x` in scoped CSS. `public/manifest.webmanifest` and a pass-through `public/sw.js` make it installable. Relative project media paths belong to the server's filesystem.

Detached cart/mixer windows and playlist-tab or cart-page pop-outs are additional controllers of the same server. Window geometry persists locally (a pop-out's per tab or page); reopening the app does not automatically reopen every detached window, and a pop-out closes when its tab or show goes.

## Renderer map

| Location | Purpose |
|---|---|
| `app/app.vue` | Main workspace and top-level window behavior |
| `app/components/` | Playlist/cart views, mixer controls, the Remote pane (`RemotePane.vue` and its tiles and editor), dialogs and settings panes |
| `app/composables/useLiveplayServer.ts` | HTTP/WebSocket connection and server commands |
| `app/composables/useProject.ts` | Project state and synchronization |
| `app/composables/useAudioEngine.ts` | UI-facing playback operations |
| `app/composables/useLiveMeters.ts` | Meter delivery and display state |
| `app/composables/usePreferences.ts` | User profile retrieval/patching |
| `app/composables/useProjectSettings.ts` | Show settings |
| `app/composables/useShowControl.ts` | Show-control actions, including the server's tab-scoped selection step |
| `app/composables/useShowTabs.ts` | Playlist tabs and cart pages: which one this window shows, editing, pop-outs, following |
| `app/composables/useCartHotkeys.ts` | Transport keys, cart position keys and keys pinned to carts |
| `app/composables/useEvents.ts` | Event plugins, connections, presets and test fires |
| `app/composables/useRemote.ts` | The Remote pane: its layout, button fires, live fader levels and the level watcher |
| `app/composables/useMissingMedia.ts` | Missing-media detection and relinking |
| `app/composables/useMidiController.ts` | MIDI input and bindings |
| `app/composables/useWorkspaceLayout.ts`, `useMixerView.ts` | Local workspace arrangement |
| `app/composables/useUiMode.ts` | Per-machine editing/show view, and whether this device follows the server's Show Mode |
| `app/composables/useCompactLayout.ts` | Phone-sized touch layout (`html.is-compact`) |
| `app/composables/useLocalization.ts` | Translations and locale |
| `app/utils/` | Meter geometry, DSP display math and shared UI helpers; `hotkeyGuard.ts` decides when a window shortcut stays out of a control's way; `remoteGrid.ts` is the Remote pane's raster (snapping, pushing controls apart) and fader taper; `scrubRate.ts` makes every fader finer as the finger strays from it; `phoneRemote.ts` finds the server from the page address |
| `locales/` | Application locale JSON |
| `tests/` | Window-bounds, settings-placement, mixer, accent-palette, open-file, audio-format, hotkey-guard, phone-remote and Remote raster checks |

Settings panes are Appearance, Playback, Audio & Metering, Hardware Outputs, Keyboard, Control Surfaces, Connections, Project, Server, Phone Remote, Accounts and About (the mixer view lives in Appearance; `#/settings/mixer` still lands there). Keep hardware mapping in Hardware Outputs and boot policy in Server; use the ownership guide when adding a field. Long panes are split into `<h4 class="settings-group-title">` groups, and `SettingsScope.vue` badges who a setting belongs to (you, this show, this computer or the server): on the pane title when the whole pane has one owner, otherwise on each group. Every setting carries a one-line `settings-help` description under it.

The Properties panel's timeline tabs (Playback, Events) share one frame, styled in `assets/styles/timeline.scss`: a toolbar with the tab's tools and `TimelineCursorTools.vue` (cursor time, Preview from cursor), the timeline with the shared ruler (`drawTimeRuler` in `app/utils/waveformRender.ts`), `TimelineNav.vue` for zoom and scroll over `app/composables/useTimelineView.ts`, and an inspector of `.insp-group` sections with `InspectorTimeField.vue` times. A new timeline tab should use the same frame. In the Properties panel, a field's description goes behind `FieldHelp.vue` (an ⓘ beside its label) rather than as a line under it; warnings stay inline. `SchemaForm.vue` takes `help-as="icon"` there and keeps descriptions inline in Settings.

## Run and package

From the repository root:

```sh
npm install
npm run dev
npm run build:client
```

The development command launches Nuxt and waits for its URL before launching Electron. Full installer builds use `npm run build`; packaging targets and bundled resources are in [package.json](package.json).

The renderer is generated into `client/.output/`. electron-builder packages it with Electron resources and the separately built server into `client/dist-electron/`; the root build collects installer artifacts into `build/`.

## State and integration

- Fetch authoritative project state after reconnect; WebSocket notifications are incremental and have no replay log.
- Store audio-affecting values in the project/server through their APIs.
- User profiles contain presentation/workflow preferences. Window placement, connection choices and local MIDI configuration live on the machine.
- UI changes to pan/DSP use live control while dragging and persisted patches for durable state.
- Item events, including HTTP requests and 2.5 customActions (migrated to events), are fired by the server; the desktop only edits them.
- The server never sends a credential: secret HTTP header values arrive masked, and sending the mask back keeps the stored value. Edit headers with the `headers` field type, which types secrets as passwords.
- Add desktop capabilities through the explicit preload bridge and corresponding IPC handler.
- Translation keys belong in `locales/en.json`; synchronize missing keys using `node scripts/sync-locale-keys.js` from the repository root.
- Keep EQ/dynamics visualization math aligned with the C++ DSP implementation.

Run the [targeted checks](../docs/DEVELOPMENT.md#checks) relevant to a change. The root/client manifests do not define a general lint or test script.
