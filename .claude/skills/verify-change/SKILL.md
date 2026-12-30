---
name: verify-change
description: Pick and run the right LivePlay checks for a change (client, server, API, locales, docs site), including end-to-end suites against a disposable server. Use before committing, or when asked to test or verify a change.
---

# Verify a change

No single command tests this repo, and no workflow runs `client/tests`. Choose
the checks from what changed (`git diff --stat` against the base branch) and run
them from the repository root.

| Changed | Run |
|---|---|
| `client/` | All seven `client/tests/*-tests.*` files, each with `node <file>`, then `npm run build:client` |
| `client/locales/en.json` | `node scripts/sync-locale-keys.js`, then translate the English text it copied into the other files |
| `server/` | Unit suites and the matching end-to-end suites, both below |
| HTTP routes, WebSocket messages, schemas | Update `docs-site/public/api/reference.json`, then `node docs-site/scripts/check-api-reference.mjs` |
| `docs-site/` | `npm run generate` in `docs-site/` (after `npm ci` there) |

`docs/DEVELOPMENT.md` has the full list.

## Server unit suites

Needs `VCPKG_ROOT`. The first build also compiles the vcpkg dependencies.

```sh
cd server
cmake --preset default -DLIVEPLAY_BUILD_TESTS=ON     # Windows: vs2022
cmake --build --preset default
cd ..
ctest --test-dir server/build --output-on-failure    # Windows: add -C Release
```

## End-to-end suites

Pick suites from the tables in `server/tests/e2e/README.md`. They load and change
projects, routing, users and preferences, so never point them at a server you did
not start.

1. Start a disposable server on a spare port, in the background. Never use 4480:
   it is the default port and may be running someone's show.

   ```sh
   DATA_DIR="$(mktemp -d)"
   server/build/liveplay-server --port 4517 --bind 127.0.0.1 --data-dir "$DATA_DIR"
   ```

2. Run the suites one at a time, for example
   `node server/tests/e2e/settings-registry-e2e.js 4517`.
3. Stop only the server you started, by its PID.

Notes:

- Suites that start their own server default to the Windows binary path. Pass
  `server/build/liveplay-server` as the server argument elsewhere.
- Suites that measure audio need a playback device. Without one, report them as
  not run; a silent render path proves nothing about routing or dynamics.
- `xair-e2e.js` moves faders on a real mixer. Run it only when the user asks for
  it and names the mixer.

## Report

List what ran and its result, what was skipped and why, and any failure that also
happens on the base branch.
