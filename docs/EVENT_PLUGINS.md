# Event plugins

An **event** makes a cue drive something outside LivePlay: a lighting desk, a video server, a mixer, a web API. The operator attaches events to an audio item in the Properties panel's **Events** tab. Each event says *when* it fires, *which plugin* carries it out, *what action*, and *where to* (a **connection**). The server does all the firing, so events work with no client connected and fire exactly once, whatever the number of clients.

A **plugin** is one C++ class compiled into the server. LivePlay ships four:

| id | Does | Connection |
|---|---|---|
| `osc` | Sends an OSC 1.0 message over UDP | host, port |
| `midi` | Note on/off, control change, program change, MIDI Show Control, raw SysEx through RtMidi | output port name (on the server machine) |
| `http` | HTTP request (method, path, headers, body); plain `http://` only | base URL, headers, timeout |
| `xair` | Behringer X Air / Midas MR mixers: recall snapshots, faders and sends with crossfades, mute, USB recorder, FX type and parameters, output routing. Finds mixers on the network and reads their strip, snapshot and FX names live | mixer address, port, max level |
| `liveplay` | This show: play, stop, pause, resume or arm (Up Next) other cues, Stop All, duck a playing cue; and the internal mixer the way `xair` works an external one: bus faders and sends with crossfades, bus mute, bus routing, bus processing (EQ, dynamics, filters, width), master level | none |

This guide covers everything needed to add another. A typical plugin is one file of 100–250 lines, and **it needs no client code**: the client builds every form from the schema your plugin publishes.

---

## 1. How an event flows

```
 Project document                          Server
 ─────────────────                         ────────────────────────────────────────────
 eventConnections: [ {id, plugin, config} ]
 items[].events:   [ {trigger, time, plugin, action, connectionId, options} ]
                                 │
           item starts playing   ▼
        ProjectState::play_item ── snapshots the item's events ─┐
                                                                ▼
        sequencer (every 50 ms) ── transport changes → start / pause / resume / end
                                ── playhead within 75 ms of a "time" marker
                                   → schedule it for exactly when it falls due
                                                                │
        ProjectState::dispatch_event_fires                      │
            resolve connectionId → the connection's config      │
            fill {placeholders} in options and config           ▼
        events::Dispatcher ── scheduler thread holds future jobs until due
                           ── one LANE (thread) per plugin; jobs run in order
                                                                │
        YourPlugin::execute(job) ───────────────────────────────┘
                                                                │
        Result → doc_patch "event_fired" { itemUuid, eventId, ok, error } to every client
```

Code map:

| File | What |
|---|---|
| `server/include/liveplay/events/plugin.hpp` | **The plugin API**: `Plugin`, `Job`, `Result`, `Host`, `FireContext`, schema helpers and option accessors. The only header a plugin includes. |
| `server/src/events/plugins/*.cpp` | One file per plugin. Read `osc.cpp` first: it is the smallest complete example. `xair.cpp` uses every capability (discovery, live options, crossfades) against a device that answers back. |
| `server/include/liveplay/events/helpers.hpp`, `osc.hpp` | Shared tools: local network interfaces, `Ramps` (timed changes), the OSC codec. Section 4. |
| `server/src/events/builtin_plugins.cpp` | The list of plugins the server loads, in display order. |
| `server/include/liveplay/events/events.hpp`, `server/src/events/dispatcher.cpp` | Dispatcher, scheduling, lanes, placeholder substitution. Plugin authors don't touch these. |
| `server/src/core/project_state.cpp` | Sequencer integration (`track_events`, `collect_event_fires`, `dispatch_event_fires`), `EventHost`, connection storage and the `customActions` migration. |
| `client/app/components/SchemaForm.vue` | Renders the schema. If your plugin needs a field type it doesn't support, that's the one place to add it. |

---

## 2. The contract

### `Plugin`

```cpp
class Plugin {
public:
    virtual std::string id() const = 0;           // "osc". Stored in every saved event: never change it.
    virtual json        schema() const = 0;       // what the client renders (section 3)
    virtual Result      execute(const Job& job) = 0;
    virtual void        stop() {}                 // optional: release sockets/ports/threads at shutdown
    virtual void        reset() {}                // optional: the show changed; drop what the old one started
};
```

### `Job`: what `execute()` receives

| Member | Contents |
|---|---|
| `action` | One of your schema's action ids. |
| `options` | The event's values for that action's fields, with `{placeholders}` already filled in. |
| `connection` | The chosen connection's `config` (values of your `connectionFields`), placeholders filled in. `{}` when `needsConnection` is false. |
| `connection_id` | Which connection that is (`""` when none). LivePlay uses it to flag a connection whose credentials need entering again. |
| `ctx` | `FireContext`: `item_uuid`, `item_name`, `event_id`, `trigger` (`time`/`start`/`end`/`pause`/`resume`/`test`), `time`, and `chain`: the cues whose events led straight here, oldest first, ending with `item_uuid`. An event fired because another event played or stopped its cue extends that event's chain; anything else starts a new one. LivePlay refuses to play a cue already in it, which is how A-starts-B-starts-A can't loop. |

You never look anything up in the project. The connection has been resolved, checked as enabled, and checked as belonging to your plugin before `execute()` runs. A missing or disabled connection is reported to the operator without reaching you.

### `Result`: what you return

```cpp
return {};                                                  // success
return Result::fail("MIDI output 'loopMIDI Port' not found"); // failure
return Result::auth_failed("HTTP 401 from …: the credentials were refused", "rejected");
```

The `error` string is shown to the operator beside the event (a red dot with a tooltip) and logged by the server. Write it for an operator at a show, not a developer: say what is wrong and with what, e.g. *"can't resolve 'desk.local'"*, *"HTTP 404 from http://10.0.0.5/api/go"*.

When the device is there but won't accept the credentials, return `Result::auth_failed(why, "rejected")`; when you have no usable credential to send, `"missing"`. LivePlay flags the connection (`auth` on it, every client sees it), shows the operator a "Sign in" prompt, and clears the flag when new credentials are entered or a later request on that connection succeeds.

### Credentials

The value of a credential-looking header in an HTTP connection's, preset's or event's `headers` (Authorization, Proxy-Authorization, Cookie, or a name containing token, key, secret, pass, auth, session, signature or credential) is a secret. LivePlay seals it on disk with a key that stays on the server machine (`secret.key`), opens it into memory on load, and never sends it to a client: every response and frame carries `••••••` in its place, and `••••••` sent back means "as stored". A plugin sees plain values in `Job`; one it can't use (still sealed, because the show was saved on another machine, or a mask nothing could restore) is detectable with `core::secrets::has_unusable_secret()` in `secret_headers.hpp`, and the HTTP plugin answers it with `auth_failed(…, "missing")` rather than sending it. A new plugin with a password field should keep it in a `headers`-style "Name: value" text or extend `for_each_http_headers` in `project_state.cpp` to cover its field.

### Option values are untrusted

`options` and `connection` come from a JSON document that a client, an API call or a hand-edited file may have written. Numbers may arrive as strings, fields may be missing, values may be out of range. Always read them through the accessors, which return your default when a value is missing or unusable:

```cpp
const std::string host = opt_string(job.connection, "host");
const int port         = opt_int(job.connection, "port", 0);      // "8000" works too
const double level     = opt_number(job.options, "level", 1.0);
const bool loop        = opt_bool(job.options, "loop", false);
```

Then validate and clamp (`std::clamp`), and fail with a clear message rather than sending garbage.

### `Host`: acting on LivePlay itself

A factory receives `Host&`, the only way a plugin may affect LivePlay. Every call is thread-safe and may block briefly.

| Verb | Does |
|---|---|
| `play_item(uuid)`, `stop_item(uuid)`, `stop_all()` | What GO / Stop / Stop All do (groups and fades included). |
| `pause_item(uuid)`, `resume_item(uuid)`, `arm_next(uuid)` | Pause, resume, set Up Next. |
| `cue_offset_db(uuid)`, `set_cue_offset_db(uuid, db)` | A *playing* cue's level relative to its own volume (0 = as set); the saved volume never changes. |
| `buses()`, `outputs()` | The project's buses as the document holds them, and the logical outputs a bus can go to. |
| `set_bus_live(id, patch)` | `gainDb`, `pan`, `dsp`, or one send as `"send": { id, levelDb }`, heard at once, **not** saved or broadcast: the steps of a fade. |
| `patch_bus(id, patch)` | Any `PATCH /api/buses` field, applied and sent to every client (their mixers follow it). It is show *state*, not the show: saving keeps the value the operator had there until they set that field again, as a desk's scene recall does. Returns `""` or the mixer's refusal. |
| `stops_use_item_fade()`, `set_stops_use_item_fade(on)` | Settings > Playback "Stopped cues use their own Stop button fade" (#85). Changed live and sent to every client; like `patch_bus`, saving keeps the operator's own setting. |
| `master_gain_db()`, `set_master_gain_db(db, final)` | The master gain; `final` tells the clients. |

A fade on the mixer is `set_bus_live` for the steps, then `patch_bus` when it lands (see `LivePlayPlugin`), so a 10 s fade is one change sent to the clients, not five hundred. Most output plugins ignore `Host`. If yours needs more, add a small verb-shaped method here and implement it in `EventHost` (`project_state.cpp`); never hand a plugin `ProjectState` itself.

### Threading rules

1. **`execute()` must be thread-safe.** It runs on a lane (one thread; that lane's jobs run one at a time, in order): a plugin with `needsConnection` gets one lane per connection, made when its first job arrives, and one more for jobs without a connection. It also runs on HTTP request threads when an operator presses **Test**. So calls for different connections can overlap: guard any state you keep (sockets, open ports, caches) with a `std::mutex`. See `OscPlugin::execute` and `MidiPlugin::send`.
2. **Block only for a bounded time.** A network round trip with a timeout is fine (`http` defaults to 2 s). Waiting forever is not: it stalls every later job on that lane, which is one device's. Other connections and plugins have their own lanes and are unaffected. A job that reaches the front of its lane more than 5 s after it was due is skipped and reported to the operator ("skipped: it would have gone … late") rather than fired late. Don't hold a plugin-wide lock while waiting on the network (OSC resolves names outside its socket lock for this reason). **Anything that takes time on purpose** (a 10 s fade) must not happen inside `execute()`: start it with `Ramps` (section 4) and return.
3. **`schema()` must be cheap and must not throw** for a missing device. It runs on every `GET /api/events/plugins`. Listing ports is fine; connecting to something is not.
4. **Exceptions** escaping `execute()` are caught and reported as failures, but prefer returning `Result::fail(...)`.
5. **`stop()`** runs once at shutdown, after every lane has finished. Close what you opened.
6. **`reset()`** runs when the show is closed or another is opened, possibly while a job is executing. Cancel what the old show set going (`ramps_.cancel()`), and release anything held for it, but keep working: unlike `stop()`, more jobs follow.

### Timing guarantees

- A `time` marker is scheduled from the sequencer's playhead reading up to 75 ms ahead, then handed to your lane when due. Measured delivery is within a few ms of the mark (`server/tests/e2e/events-e2e.js` asserts ±40 ms).
- Markers before where playback starts don't fire. Neither do markers jumped over by a forward seek. A loop or backward seek re-arms the markers ahead of the playhead. A marker never fires while its cue is paused short of it: one already scheduled is held, then cancelled and re-armed, and resuming fires it on its mark (within one 50 ms sequencer pass of the resume when it was that close). One the audio reached just before the pause fires at once.
- **Stop All** cancels every scheduled marker, and the cues it stops fire no more markers while they fade. Their `end` events fire only when the show's *Stop All fires "On end" events* setting is on (off by default), and even then none of them may start or resume a cue.
- **Panic** (a second Stop All before the first has finished, from any client, or `POST /api/transport/panic`) stops every cue at once and kills every event: scheduled markers, jobs waiting on your lane (one already in `execute()` finishes), and running `Ramps` (your `reset()` is called). No stopped cue fires an `end` event, whatever the setting says.
- `start` fires when the item is played. `end` fires once per play: at natural end, when stopped (including Stop All), or when a crossfade hands over to the next cue. `pause` and `resume` fire on transport changes.

If your action takes time to *start* (a TCP handshake, say), connect lazily on the first job and keep the connection open, so later cues don't pay that cost.

---

## 3. Schema reference

`schema()` returns:

```jsonc
{
  "id": "osc",                       // must equal id(); checked at boot (the plugin is rejected otherwise)
  "label": "OSC",                    // shown in pickers
  "icon": "settings_input_antenna",  // a Material Symbols name: https://fonts.google.com/icons
  "description": "One line: what it talks to.",
  "needsConnection": true,           // false: events have no connection picker (like `liveplay`). Read once, at registration
  "discoverable": true,              // optional: "Find on network" (implement discover(), section 4)
  "connectionFields": [ Field, ... ],
  "actions": [
    { "id": "message", "label": "Send message",
      "summary": "{address}",        // optional one-line list summary; {fieldId} is replaced by the value
      "testOnly": false,             // optional: only for the connection editor's Test (see below)
      "fields": [ Field, ... ] }
  ],
  "levels": [                        // optional: live faders for the Remote pane (section 4)
    { "id": "fader", "label": "Fader", "summary": "{strip}",
      "min": -90, "max": 10, "unit": "dB",
      "maxFrom": "maxLevelDb",       // optional: a number field of the connection that caps it lower
      "mute": true,                  // true, false, or a field id: a mute button only when that field is filled in
      "feedback": true,              // read_levels() can read it back from the device
      "fields": [ Field, ... ] }     // which strip, which send: the values arrive as LevelTarget.options
  ]
}
```

**Give a plugin whose actions change a device a harmless `testOnly` action** ("Check connection"). The connection editor's **Test** picks it first, and events never see it. Otherwise Test defaults to your first action, and pressing it would, say, recall a mixer snapshot.

A **Field** (build it with `field(id, label, type, extra)`):

| Key | Meaning |
|---|---|
| `id` | Key in `options` / `config`. Stored in projects: never rename it. |
| `label` | Shown beside the input. |
| `type` | One of the types below. |
| `default` | Filled in when an event or connection is created, or the action changes. Always give one. |
| `required` | Marks the field in the form. Your `execute()` must still validate. |
| `min`, `max`, `step` | For `number` / `integer`. |
| `placeholder`, `help` | Input placeholder; a help line under the input. |
| `options` | For `enum`: `[{ "value", "label" }]`; build with `options_list({{"go","GO"}, ...})`. |
| `allowCustom` | For `enum`: also accept a typed value, e.g. a MIDI port that isn't plugged in right now. |
| `fields` | For `list`: the fields of one row. |
| `showIf` | `{ "field": "<sibling id>", "equals": [values...] }`: show only when that sibling has one of these values. |
| `optionsFrom` | For `enum`: read the options live from the device through your `options()` (section 4). `options` stays the fallback, so give one. |
| `dependsOn` | With `optionsFrom`: sibling field ids whose values change the list; the client refetches when they change and sends them in `values`. |
| `unit` | Shown after a number input ("dB", "s"). Display only. |
| `timelineSpan` | For a `number` in seconds: how long the action runs once fired (a fade, a ramp). The Events timeline draws it as a band from the marker, so operators see the move, not just its start. At most one per action. |

| `type` | Input | Value in `options` |
|---|---|---|
| `string` | single-line text | string |
| `text` | multi-line text | string |
| `headers` | "Name: value" rows; credential values typed and shown as dots | string ("Name: value" lines) |
| `number` | number input | number |
| `integer` | number input, whole numbers | number |
| `boolean` | toggle | bool |
| `enum` | select (combo box with `allowCustom`) | the option's `value` |
| `item` | picker of the project's cues and groups | item uuid |
| `list` | repeatable rows, each its own sub-form | array of objects |

**Placeholders.** Every string in `options` and in the connection's `config` may contain `{item.name}`, `{item.uuid}`, `{trigger}` and `{time}` (seconds, 3 decimals). They are substituted before `execute()` sees the job, so plugins get final values. Don't explain them in a field's `help`: the client shows one translated hint under every action with text fields.

**Labels are written in English, and translated by the client.** Schemas come from the server in English, and that's all a plugin has to provide. The client overlays translations from its locale files when a key exists, and otherwise shows your English, so an untranslated plugin still works (`localizeSchema` in `client/app/utils/events.ts`):

| Key in `client/locales/<lang>.json` | Replaces |
|---|---|
| `eventPlugins.<plugin>.label`, `.description` | plugin label and description |
| `eventPlugins.<plugin>.actions.<action>` | action label |
| `eventPlugins.<plugin>.summaries.<action>` | the action's `summary` template (keep its `{field}` placeholders) |
| `eventPlugins.<plugin>.connection.<field>.label`, `.help` | a connection field |
| `eventPlugins.<plugin>.fields.<field>.label`, `.help` | an action field (list-row fields too) |
| `eventPlugins.<plugin>.options.<field>.<value>` | an enum option's label (`.` in the value written as `_`) |
| `eventPlugins.<plugin>.levels.<level>` | a live level kind's label |
| `eventPlugins.<plugin>.levelSummaries.<level>` | a live level kind's `summary` template |

Ids and values are never translated; they're what gets saved. For a built-in plugin, add its English keys to `en.json` and translations to the other locales. Keep labels short, and leave standard industry terms (GO, CC, Universe) as they are.

---

## 4. Capabilities and helpers

Every plugin implements `id()`, `schema()` and `execute()`. The rest is opt-in, and works the same for every plugin.

### Discovery: "Find on network"

Declare `"discoverable": true` and implement:

```cpp
std::vector<Discovered> discover(std::chrono::milliseconds budget) override;
// Discovered{ label: "Stage — XR18 at 192.168.1.20", name: "Stage", config: {{"host", "192.168.1.20"}} }
```

The connection editor shows the results; picking one merges `config` into the connection and, for a new one, takes `name`. Return within `budget`. Broadcast on **every** interface's own broadcast address, from a socket bound to that interface (`local_ipv4_interfaces()`); `255.255.255.255` alone often leaves through a VPN adapter and finds nothing. `XAirPlugin::discover` is the worked example. Route: `POST /api/events/discover`.

### Live option lists: names from the device

Give an `enum` field `"optionsFrom": "<source>"` (and `"dependsOn"` if the list depends on other fields), then implement:

```cpp
OptionsResult options(const std::string& source, const json& connection, const json& values) override;
```

`connection` is the connection's config (the unsaved draft while one is being edited), and `values` holds the `dependsOn` fields' current values. Return `{value, label}` options. If the device can't be reached, **still return the static options** and set `error`: the client shows the reason under the field and the show stays editable with the device off. The client caches answers for 10 s, and a refresh button beside the field re-reads them. Keep the wait bounded (a few hundred ms). Route: `POST /api/events/options`.

The X Air plugin's sources are `strips`, `send-sources`, `sends`, `snapshots`, `fx-slots`, and `fx-params` (`dependsOn: ["slot"]`: the parameters of the effect loaded in that slot).

### `Ramps`: crossfades without blocking

```cpp
Ramps ramps_;   // a member; one thread for all of the plugin's fades
ramps_.start(key, from, to, seconds, [=](double v) { send(v); });
```

`start` calls the setter every 20 ms, then once more with exactly `to`, on the ramp thread, and returns at once. A new ramp on the same `key` replaces the running one (the newest cue wins, as on a desk). `seconds <= 0`, or `from == to`, calls the setter once with `to`, immediately. Choose the domain you interpolate in: the X Air plugin ramps faders in **dB** (even loudness steps) and FX parameters in the knob's 0..1 travel. Read the current value from the device for `from` when you can; when you can't, and the steps don't save, start a replacing fade from `ramps_.current(key)` (where the running one is now) rather than from a saved value, or a re-fired fade jumps back. Call `ramps_.cancel()` in your `reset()` and `ramps_.stop()` in your `stop()`.

### Live levels: faders on the Remote pane

The Remote pane is a grid of buttons and faders an operator lays out for a show, mostly to work a desk from a phone or tablet. A button fires event steps through `execute()`, as any event does, so every plugin already works there. A **fader** needs more: declare the kinds of level your device has under `"levels"` in the schema (section 3), and implement

```cpp
Result     set_level(const json& connection, const LevelTarget& target,
                     std::optional<double> db, std::optional<bool> muted) override;
LevelsRead read_levels(const json& connection, const std::vector<LevelTarget>& targets) override;
```

`LevelTarget` is `{ kind, options }`: one of your `levels` ids, and the values of that kind's `fields` (placeholders are not substituted; there is no cue).

- **`set_level`** is called while the operator drags, from the Remote service's one writer thread (never a lane), with only the latest value: older moves are dropped. `db` is already held under the connection's `maxFrom` field, when the kind names one; either argument may be missing. Send and return, without waiting for an answer. A running `Ramps` fade on the same level should give way: a zero-length `ramps_.start` on its key replaces it (the hand on the fader wins).
- **`read_levels`** lets the pane follow a fader moved at the desk. It is called about four times a second while at least one Remote pane with a fader on your connection is open, and never otherwise. Return one `LevelValue{db, muted}` per target, in order; leave a value empty when the device didn't say, or set `error` when it didn't answer at all (the faders then show as offline). Keep the wait bounded, a few hundred ms. Only kinds declared `"feedback": true` are read; the others show what LivePlay last sent.

Only connections the operator marked **Remote control** (`"remote": true`, section 9) are offered on the pane. The X Air plugin is the worked example (`fader`: a strip's fader and mute; `send`: a strip's send to a bus); the OSC plugin's `level` drives any address, scaled as a fader position, dB or linear gain, with no read-back. The routes (`PUT /api/project/remote`, `POST /api/project/remote/controls/<id>/fire`, `POST /api/project/remote/controls/<id>/level`) and the WebSocket messages (`remote_watch`, `remote_level`, doc_patch `remote_levels`, `remote_layout_changed`) are in the API reference.

### Network helpers

- `local_ipv4_interfaces()`: each interface's address and broadcast address.
- `local_address_for(device_ip)`: the local address on the device's subnet. **Bind your socket to it** before talking to a device that answers back: bound to `0.0.0.0` on a machine with a VPN, the request can leave from the VPN address, and the reply never arrives.

### OSC codec (`liveplay/events/osc.hpp`)

`osc::encode(Message)` and `osc::decode(bytes, size)` for OSC 1.0 messages (`i f s b T F N`). A message with no arguments still carries the `,` type tag, which is how most devices are asked for a value. The transport is yours; asio comes with Crow.

## 5. Adding a plugin, step by step

Say you are adding `artnet` (DMX over Art-Net).

1. **Create `server/src/events/plugins/artnet.cpp`** from the template in section 6.
2. **Declare the factory** in `server/include/liveplay/events/plugin.hpp`, beside the others:
   ```cpp
   std::unique_ptr<Plugin> make_artnet_plugin(Host& host);
   ```
3. **Register it** in `server/src/events/builtin_plugins.cpp` (the list order is the order the client offers plugins in):
   ```cpp
   make_liveplay_plugin,
   make_artnet_plugin,
   ```
4. **Compile it**: add `src/events/plugins/artnet.cpp` to the `# Event system` block of `add_executable(liveplay-server ...)` in `server/CMakeLists.txt`.
5. **Dependencies**, if any: add the vcpkg port to `server/vcpkg.json` (no `version>=` unless it is genuinely needed; the baseline pins versions). Then `find_package` it and add it to `target_link_libraries` in `server/CMakeLists.txt`. Prefer a header-only library or what is already linked: Crow brings standalone **asio**, enough for UDP/TCP (`osc.cpp` uses it). On Linux, a library that needs system dev packages must also be installed by both workflows in `.github/workflows/`. On Windows, a DLL dependency ships automatically (the installer copies every `*.dll` next to the server); check it with a packaged build.
6. **Build**: `npm run server:build`. At boot the server logs and rejects a plugin whose schema `id` doesn't match `id()`, or whose id is already registered.
7. **Try it**: open a project, add a connection under **Settings → Connections**, press **Test**, then add an event in a cue's **Events** tab and play the cue. Or use the API (section 7).
8. **Test it**: extend `server/tests/e2e/events-e2e.js` or add a sibling suite with a local listener for your protocol (the OSC and HTTP checks show the pattern: bind a UDP or TCP listener on port 0, point a connection at it, assert on what arrives). Add it to the table in `server/tests/e2e/README.md`.
9. **Document it**: add a row to the table at the top of this file. The API reference (`docs-site/public/api/reference.json`) needs no change for a new plugin; it does for a new route.

No client change is needed unless you need a new field *type*. In that case, add it to `FieldSchema['type']` in `client/app/types/events.ts`, render it in `client/app/components/SchemaForm.vue`, and handle its default in `client/app/utils/events.ts`.

---

## 6. Template

```cpp
// =============================================================================
// events/plugins/example.cpp — <one line: what it talks to and over what>
// -----------------------------------------------------------------------------
// <Why it exists / what gear speaks this. Any protocol quirks worth knowing.>
// =============================================================================
#include "liveplay/events/plugin.hpp"

#include <mutex>

namespace liveplay::events {
namespace {

class ExamplePlugin final : public Plugin {
public:
    std::string id() const override { return "example"; }

    json schema() const override {
        return json{
            {"id", "example"},
            {"label", "Example"},
            {"icon", "extension"},
            {"description", "What it talks to."},
            {"needsConnection", true},
            {"connectionFields", json::array({
                field("host", "Host", "string",
                      {{"default", "127.0.0.1"}, {"required", true}}),
                field("port", "Port", "integer",
                      {{"default", 9000}, {"min", 1}, {"max", 65535}}),
            })},
            {"actions", json::array({
                json{{"id", "go"}, {"label", "Go"}, {"summary", "cue {cue}"},
                     {"fields", json::array({
                         field("cue", "Cue", "string", {{"default", "1"}}),
                     })}},
            })},
        };
    }

    Result execute(const Job& job) override {
        const std::string host = opt_string(job.connection, "host");
        const int port = opt_int(job.connection, "port", 0);
        if (host.empty() || port <= 0 || port > 65535)
            return Result::fail("Example connection needs a host and a port");

        if (job.action == "go") {
            const std::string cue = opt_string(job.options, "cue");
            if (cue.empty()) return Result::fail("no cue number");
            std::lock_guard lock{mutex_};   // execute() also runs on Test threads
            // ... send it; on failure:
            // return Result::fail("couldn't reach " + host + ": " + why);
            return {};
        }
        return Result::fail("unknown Example action '" + job.action + "'");
    }

    void stop() override {
        std::lock_guard lock{mutex_};
        // close sockets / ports
    }

private:
    std::mutex mutex_;
};

} // namespace

std::unique_ptr<Plugin> make_example_plugin(Host&) { return std::make_unique<ExamplePlugin>(); }

} // namespace liveplay::events
```

Style: match the existing plugins. Use a header block that says what the plugin talks to and why. Comments explain *why*, not what. Validate early and fail with operator-readable errors.

---

## 7. Testing through the API

All routes need the usual credentials when accounts are on (`Authorization: Bearer <token>`).

```sh
# Schemas, as the client sees them
curl http://127.0.0.1:4480/api/events/plugins

# Fire one event now, against an unsaved connection
curl -X POST http://127.0.0.1:4480/api/events/test -H 'content-type: application/json' -d '{
  "event": { "plugin": "osc", "action": "message",
             "options": { "address": "/test", "args": [{ "type": "i", "value": 1 }] } },
  "connection": { "id": "draft", "plugin": "osc", "config": { "host": "127.0.0.1", "port": 9000 } }
}'
# → { "ok": true }  or  { "ok": false, "error": "..." }

# Connections of the open project
curl http://127.0.0.1:4480/api/events/connections
curl -X PUT http://127.0.0.1:4480/api/events/connections -H 'content-type: application/json' \
     -d '{ "connections": [ { "id": "c1", "name": "Desk", "plugin": "osc", "config": { "host": "10.0.0.5", "port": 8000 } } ] }'
```

Use a spare port and a scratch data directory for a test server (`liveplay-server --port 4517 --data-dir <tmp>`), never 4480: that may be someone's running show. Every fire is logged as `EVENT: <trigger> '<item>' <plugin>/<action> ok|failed: <why>`, and broadcast to clients as the `event_fired` doc_patch.

---

## 8. Compatibility rules

Saved projects store your plugin's `id`, action ids, field ids and option values. Once released:

- **Never rename or remove** a plugin id, action id or field id. To retire one, keep accepting it in `execute()`, and drop it from the schema only when nothing can still be using it.
- **Add** fields with a `default`, and treat a missing value as that default in `execute()` (the accessors' `def` argument): older events won't have it.
- **Change a meaning** only by adding a new action or field.
- Connection `config` follows the same rules.

---

## 9. Data shapes (reference)

```jsonc
// Project root
"eventConnections": [
  { "id": "uuid", "name": "Lighting desk", "plugin": "osc", "enabled": true,
    "config": { "host": "192.168.1.50", "port": 8000 },
    "remote": true,               // optional: offered on the Remote pane (which shows only when one is)
    // Optional: named settings any event on this connection can reuse.
    "presets": [
      { "id": "uuid", "name": "House to half", "action": "message",
        "options": { "address": "/eos/sub/1", "args": [] } }
    ] }
]

// On an audio item
"events": [
  { "id": "uuid", "name": "Chorus", "enabled": true,
    "trigger": "time",            // time | start | end | pause | resume
    "time": 62.5,                 // file seconds, "time" only (same timeline as inPoint/outPoint)
    "plugin": "osc", "action": "message", "connectionId": "uuid",
    "options": { "address": "/eos/cue/12/go", "args": [] } }
]
```

```jsonc
// Project root: the Remote pane's layout, on a grid of `columns` (2..12)
"remote": {
  "columns": 4,
  "controls": [
    { "id": "c1a2b3c4d", "kind": "action", "label": "Band", "color": "#e0457b", "icon": "music_note",
      "x": 0, "y": 0, "w": 2, "h": 1,
      // Fired in order, like an event each (a preset id works as on events)
      "steps": [ { "connectionId": "uuid", "action": "snapshot", "options": { "snapshot": 2 } } ] },
    { "id": "c5e6f7g8h", "kind": "level", "label": "Vox", "x": 2, "y": 0, "w": 1, "h": 3,
      "connectionId": "uuid", "level": "fader", "options": { "strip": "ch/01" } },
    { "id": "c9i0j1k2l", "kind": "label", "label": "Monitors", "x": 0, "y": 1, "w": 2, "h": 1 }
  ]
}
```

The server cleans the layout on every write: a repeated id keeps only its first control, cells are clamped into the grid, a control's size is limited, and header-type options are dropped (a Remote button can't carry credentials). Controls may not overlap; the client keeps them apart by pushing the ones below down.

**Presets.** An event with a `presetId` takes its action and options from that preset on its connection when it fires, so a plugin never sees the difference: `job.action` and `job.options` arrive already resolved. If the event has options of its own, they override the preset's single fields. A preset that no longer exists stops the event with an error rather than firing something else.

Before 2.6, items could carry `customActions` (`play-item`, `play-index`, `stop-all`, `http-request`). The server migrates them into `events` on load; an HTTP target becomes a connection per origin. Migrated time events carry `once: true` (they fire once per play, not again on a loop or seek back, as 2.5's did), and a migrated Stop All uses the LivePlay plugin's `stopFade: "cue"` option (each cue over its own Stop fade, as 2.5 stopped them). A body is sent as 2.5 sent it (JSON only when it said `json`, otherwise a URL-encoded form), and an action at or before the cue's in-point becomes a `start` event, since 2.5 fired those on the first pass. The upgrade notes targets that now behave differently: HTTPS (not supported) and `localhost` (now the server's machine). See `migrate_custom_actions` in `project_state.cpp`.

REST and WebSocket details: `GET/PUT /api/events/connections`, `GET /api/events/plugins` `POST /api/events/test` and `GET /api/events/jobs/<id>` (a slow test answers with a job to collect), plus the doc_patch ops `event_fired` and `event_connections_changed`, are all in the API reference (`docs-site/public/api/reference.json`, published with the docs site).
