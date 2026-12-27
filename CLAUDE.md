# LivePlay

Free, open-source audio playback for live shows: cue lists, cart buttons, mixing,
routing and show control. A C++20 server does all the audio work; an Electron /
Nuxt desktop app controls it. This runs during live shows, so an operator must
never lose audio, control or a saved show because of a change.

Start with [docs/README.md](docs/README.md), which indexes the contributor guides.
Read the guide for an area before changing it.

## Commands

Run from the repository root. Prerequisites and the full list are in
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

| Command | Does |
|---|---|
| `npm install` | Install the root and `client` workspace (npm, one root lockfile) |
| `npm run server:build` | Configure and build the C++ server; needs `VCPKG_ROOT` |
| `npm run dev` | Start Nuxt and Electron |
| `npm run server:run -- --port 4517 --data-dir <tmp>` | Run a disposable server |
| `npm run build:client` | Generate the renderer |
| `node client/tests/<file>` | Run one client check; there is no `npm test` or lint script |
| `ctest --test-dir server/build --output-on-failure` | Server unit suites; configure with `-DLIVEPLAY_BUILD_TESTS=ON` first |
| `node docs-site/scripts/check-api-reference.mjs` | Check the API catalog against the server source |
| `node scripts/sync-locale-keys.js` | Copy missing locale keys from English |

The `verify-change` skill (`.claude/skills/`) says which checks fit which change
and how to run end-to-end suites safely.

## Architecture

| Path | Role |
|---|---|
| `server/` | Audio engine, open project, output routing, users, item events, HTTP/WebSocket API ([guide](server/README.md)) |
| `client/app/` | Nuxt 4 / Vue 3 renderer, SPA only (`ssr: false`) ([guide](client/README.md)) |
| `client/electron/` | Windows, native dialogs, local server lifecycle, IPC through `preload.js` |
| `docs-site/` | Public website and the API reference; separate npm package ([guide](docs-site/README.md)) |
| `scripts/` | Build, version and locale helpers ([guide](scripts/README.md)) |

- **The server is the authority.** Clients send commands and render state. Media
  paths and file dialogs refer to the server's filesystem, which may be another
  computer.
- **Several clients can be connected at once,** including detached windows of the
  same app. State changes must reach all of them.
- **Every setting has one owner:** server, user, project, machine or session.
  Choose it with [docs/OWNERSHIP_MODEL.md](docs/OWNERSHIP_MODEL.md).
- **Item events** (OSC, MIDI, HTTP, X Air, LivePlay) fire from the server. A new
  plugin publishes a schema and usually needs no client code; see
  [docs/EVENT_PLUGINS.md](docs/EVENT_PLUGINS.md).
- **Mixing and DSP** are described in [docs/BUS_ARCHITECTURE.md](docs/BUS_ARCHITECTURE.md).

## Conventions

- Commits follow Conventional Commits with a scope where it helps: `fix(server):`,
  `feat(client):`, `docs(site):`, `i18n:`, `test:`, `ci:`.
- Work on a feature or fix branch, not directly on `main` or a `*-dev` version
  branch. Bring a branch up to date by merging its base.
- Name branches `<type>/<short-topic>` after what the change does: `feature/cart-actions`,
  `fix/server-exit-on-signal`, `docs/…`, `chore/…`. Never push a generated name such
  as `claude/hopeful-gates-x1y2z3`. If a session starts on one, create a properly
  named branch before the first push and open the pull request from that.
- Changed an HTTP route, WebSocket message or schema? Update
  `docs-site/public/api/reference.json`, and the counts in `docs/API_AUDIT.md`, in
  the same change. The catalog is the contract; other docs link to it.
- New UI text goes in `client/locales/en.json`, then the other 20 locales. The sync
  script only copies the English, so translate what it adds. The website has its
  own locales in `docs-site/public/locales/`.
- New desktop features go through `preload.js` and an IPC handler.
- Keep the EQ and dynamics curves in the client in step with the C++ DSP.
- Saved shows outlive releases: never rename or remove an event plugin, action or
  field id once it is released.
- No filesystem access, blocking locks or allocation in audio callbacks.

## Gotchas

**Development server**

- `npm run dev` does not rebuild an existing server. Run `npm run server:build`
  after C++ changes.
- On a fresh clone, run `npm run server:build` before `npm run dev`. The automatic
  first build in `scripts/ensure-server.js` calls `cmake --build --preset` from the
  root, where there is no presets file, and fails.
- The desktop app starts the server detached. It keeps running after the app quits
  and is picked up again next time, so you may be testing an old binary. Stop it
  after rebuilding.
- Never test against port 4480 (the default) unless you started that server; it may
  be running a show. Use a spare port and a scratch `--data-dir`.
- The renderer loads its locales through `window.electronAPI`. In a plain browser,
  such as a Playwright test, the UI shows raw keys unless you stub it.

**Server code**

- Never take the project-state or engine locks while holding `ws_mutex`. HTTP
  handlers take them in the other order, so it deadlocks. Build the payload first,
  then lock `ws_mutex` to send (see `broadcast_loop` in
  `server/src/net/control_server.cpp`).
- Keep the `signal_clear()` call before Crow starts. Without it Crow takes over
  SIGINT/SIGTERM and the process does not exit.
- "Accounts exist" and "sign-in required" are separate. Gate access on
  `UserStore::auth_required()`.
- With sign-in required, a new HTTP route accepts any valid sign-in or token by
  default. If it needs an administrator or must refuse API tokens, add it to
  `access_for()` or `api_token_forbidden()` in `control_server.cpp`.
- The server builds with MSVC, Clang and GCC. Windows cannot delete an open file, so
  close streams in tests before removing their folder.

**Client code**

- Keep `devtools.timeline` disabled in `client/nuxt.config.ts`. An import cycle
  between `useCartItems` and `useProject` makes it crash to a white screen.
- `npx vue-tsc --noEmit -p tsconfig.json` in `client/` already reports errors on
  `main`. Compare with the base branch instead of expecting zero.

**Build and CI**

- `npm run build:client` leaves a `client/dist` symlink that `.gitignore` does not
  catch. Do not commit it; stage files by name.
- Changing the version in the root `package.json` on `main` publishes a release. Do
  not bump versions unless asked, and then use `npm run bump`.
- CI runs the server build and unit suites only when server files change, and never
  runs `client/tests`. Run those yourself.
- Many end-to-end suites need an audio device, and `xair-e2e.js` drives a real
  mixer. Read [server/tests/e2e/README.md](server/tests/e2e/README.md) first.
