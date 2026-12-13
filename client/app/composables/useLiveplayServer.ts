// =====================================================================
// useLiveplayServer.ts
// ---------------------------------------------------------------------
// Central client for the LivePlay C++ server (post-Milestone 3).
//
// One instance per app. Owns:
//   * the WebSocket connection at /ws (with auto-reconnect)
//   * a thin typed REST wrapper for /api/*
//   * reactive state: connection status, cue list, mixer channels,
//     device list — kept in sync with the server.
//
// All audio playback in the refactored client flows through here. Howler
// and WaveSurfer have been removed from the dependency tree; transport
// commands are JSON WebSocket messages, waveforms are rendered from the
// server's downsampled buckets, meters come over the WS broadcast.
//
// Usage (anywhere in a component):
//   const server = useLiveplayServer();
//   server.connect();                    // safe to call repeatedly
//   server.play(cueId);                  // fire WS command
//   await server.fetchCues();            // populate state.cues
//   watch(server.connected, ...);        // react to connection state
// =====================================================================
import { reactive, ref, shallowRef, computed } from 'vue';
import type { Bus, BusDsp } from '~/types/project';
import { pageServerBase, guessDeviceName, takeHandoverCode } from '~/utils/phoneRemote';
import type {
  EventConnection,
  EventTestRequest,
  EventTestResult,
  EventOptionsResult,
  DiscoveredDevice,
  PluginSchema,
} from '~/types/events';
import type {
  CueId,
  DeviceId,
  MasterChannelIndex,
  MetersBroadcast,
  MixerChannelId,
  ServerCue,
  ServerDeviceInfo,
  ServerFsListing,
  ServerMixerChannel,
  ServerWaveform,
} from '~/types/server';

/** GET /api/media/missing: an audio item whose media file the server can't find. */
export interface MissingMediaEntry {
  uuid: string;
  displayName: string;
  mediaFileName: string;
  mediaPath: string;
}

/** GET /api/remote: phone remote settings, for this machine's Settings pane. */
// `away`: paired through the tunnel with a one-time code, not on the venue Wi-Fi.
export interface RemoteDevice { id: string; name: string; createdAt: number; lastUsedAt: number; away?: boolean }
export interface RemoteSettings {
  enabled: boolean;
  pin: string;
  trustProxy: boolean;
  allowedHosts: string[];
  machineNames: string[];
  port: number;
  bind: string;
  servesUi: boolean;
  pausedFor: number;
  // The Cloudflare Tunnel's host name while one runs (set by the desktop app),
  // else null.
  tunnelHost?: string | null;
  devices: RemoteDevice[];
}

/** POST /api/remote/handover: a one-time code onto the tunnel's address. */
export interface RemoteHandover { code: string; expiresIn: number; url: string }

/** GET /api/outputs: the machine's logical-output map, plus the built-in names. */
export interface OutputMapChannel { device: string; hwChannel: number }
export interface OutputMapEntry   { name: string; channels: OutputMapChannel[] }
export interface OutputMap {
  version: number;
  outputs: OutputMapEntry[];
  builtin?: string[];
}

// ---------------------------------------------------------------------
// Singleton — created lazily on first useLiveplayServer() call.
// ---------------------------------------------------------------------
let _instance: ReturnType<typeof createClient> | null = null;

export function useLiveplayServer() {
  if (!_instance) _instance = createClient();
  return _instance;
}

// True in a plain browser (a phone or tablet opening the page the server
// serves for phone remote), false inside the desktop app.
export const IN_BROWSER = typeof window !== 'undefined' && !(window as any).electronAPI;

function createClient() {
  // ---- Server URL config (persisted via localStorage) ---------------
  // Desktop: the stored choice, else the local server. Browser: the server
  // that served this page, always — the UI and the API share one origin, so a
  // phone that scanned the QR code never types an address, and a stale stored
  // address from another venue cannot point it somewhere else.
  const defaultUrl = (IN_BROWSER && pageServerBase()) ||
                     (typeof window !== 'undefined' &&
                      window.localStorage?.getItem('liveplay.serverUrl')) ||
                     'http://127.0.0.1:4480';
  const serverUrl = ref<string>(defaultUrl);

  const httpBase = computed(() => serverUrl.value.replace(/\/+$/, ''));
  // The socket carries the token in the query string because a browser cannot
  // set headers on a WebSocket handshake — the API has no room for them. Named
  // access_token to match the server, and deliberately different from the
  // one-shot `token` the export flow puts on /api/file/download.
  const wsUrl    = computed(() => {
    const base = httpBase.value.replace(/^http/i, 'ws') + '/ws';
    return authToken.value
      ? base + '?access_token=' + encodeURIComponent(authToken.value)
      : base;
  });

  // ---- Authentication (U3) ------------------------------------------
  // Off unless the server says otherwise. An installation with no accounts
  // behaves exactly as it did before 2.5, which is the whole point: none of
  // this appears until someone turns it on.
  const authRequired  = ref(false);
  // How many accounts the server holds, whether or not it is asking for one.
  const authUserCount = ref(0);
  // `avatar` is the account's picture as a data URL, or null — carried by
  // /api/auth/me and the login reply so the Users pane can show the signed-in
  // person's face without a second request.
  const authUser      = ref<{ id: string; name: string; role: string; avatar?: string | null } | null>(null);
  // True when the server wants a login and we cannot supply one. The socket
  // stays shut while it is set — see connect(). Without that guard an
  // unauthenticated client would sit in a reconnect loop against a server
  // refusing every handshake, looking to the operator like a network fault.
  const needsLogin    = ref(false);
  // True when the server has no accounts at all and is inviting the first one.
  const needsSetup    = ref(false);
  const authError     = ref<string | null>(null);
  const authChecked   = ref(false);

  // ---- Phone remote pairing -----------------------------------------
  // While the server's phone remote is on, a browser on another device must
  // pair with the PIN shown on the desktop before it may control anything.
  // The device token it gets is stored and sent exactly like an account
  // token (Authorization header, access_token on the socket), so nothing else
  // in this file needs to know which kind it holds.
  const remoteEnabled  = ref(false);
  const needsPairing   = ref(false);
  const pinLength      = ref(6);
  const pairError      = ref<string | null>(null);
  // Seconds until the server accepts another PIN from this device (lockout).
  const pairRetryAfter = ref(0);
  // Bumped on every remote_changed broadcast, so the Settings pane re-reads
  // the device list when a phone pairs (which does not change `enabled`).
  const remoteRevision = ref(0);
  // This page came through the Cloudflare Tunnel: no PIN here, only a
  // one-time code from the show computer or from a phone already paired.
  const viaTunnel      = ref(false);
  // https://<tunnel host> while a tunnel runs, for a phone on the venue Wi-Fi
  // that wants to carry on away from it. Only told to paired devices.
  const tunnelUrl      = ref<string | null>(null);
  // A one-time code that arrived in this page's address (#handover=…). Taken
  // out of the address at once, so it is not in the history or a bookmark,
  // and redeemed once the server has said pairing is needed.
  let pendingHandover: string | null = null;
  function dropHandoverFromAddress() {
    if (!takeHandoverCode(window.location.hash)) return;
    try { window.history.replaceState(window.history.state, '', window.location.pathname + window.location.search); }
    catch { /* the code is single-use; leaving it visible is untidy, not unsafe */ }
  }
  if (IN_BROWSER && typeof window !== 'undefined') {
    pendingHandover = takeHandoverCode(window.location.hash);
    // Now, and again once it is used: the router's first navigation can put
    // back the address it read before this ran.
    dropHandoverFromAddress();
  }

  function loadStoredToken(): string {
    try { return window.localStorage?.getItem('liveplay.authToken') || ''; }
    catch { return ''; }   // private browsing, or storage disabled
  }
  const authToken = ref<string>(
    typeof window !== 'undefined' ? loadStoredToken() : '');

  function storeToken(token: string) {
    authToken.value = token;
    try {
      if (token) window.localStorage?.setItem('liveplay.authToken', token);
      else       window.localStorage?.removeItem('liveplay.authToken');
    } catch { /* nothing we can do, and nothing that should break the desk */ }
  }

  // A token the server no longer honours is worse than none: it makes every
  // request fail in a way the UI cannot explain. Drop it and ask for a login.
  function clearCredentials() {
    storeToken('');
    authUser.value = null;
    needsLogin.value = authRequired.value;
  }

  // Trailing slashes and surrounding space are not a different server; httpBase
  // already strips them off everything we actually send.
  const sameServer = (a: string, b: string) =>
    a.trim().replace(/\/+$/, '') === b.trim().replace(/\/+$/, '');

  function setServerUrl(url: string) {
    // Is this a RE-TARGET or just someone naming the server we are already on?
    // Most callers are the latter: the startup plugin hands us whatever the
    // Electron config says on every window's boot, and the welcome screen does
    // the same on its way into a project. Only a genuine change may touch the
    // credential below, which is why this is measured before anything moves.
    const retarget = !sameServer(url, serverUrl.value);

    serverUrl.value = url;
    if (typeof window !== 'undefined') {
      window.localStorage?.setItem('liveplay.serverUrl', url);
    }
    if (retarget) {
      // A different server is a different account list, so the token we hold is
      // meaningless there — and worse than meaningless, since presenting it
      // would fail in a way that looks like the new server is broken.
      storeToken('');
      authUser.value = null;
    }
    // Ask this server what it expects either way: same URL does not mean the
    // same posture, since accounts can have been added or removed since.
    authChecked.value = false;
    // URL change → treat as a brand-new session. Force re-fetch on next
    // onopen by clearing the first-connect guard.
    hasEverConnected = false;
    disconnect();
    void checkAuth().then(() => { if (!needsLogin.value && !needsPairing.value) connect(); });
  }

  // ---- Reactive state -----------------------------------------------
  const connected     = ref(false);
  const reconnecting  = ref(false);
  const lastError     = ref<string | null>(null);
  const cues          = ref<ServerCue[]>([]);
  const mixerChannels = ref<ServerMixerChannel[]>([]);
  const devices       = ref<ServerDeviceInfo[]>([]);

  // Live meter snapshot, replaced wholesale on each WS frame. shallowRef
  // because we never mutate the object — only swap the whole reference.
  const meters = shallowRef<MetersBroadcast | null>(null);

  // Optional subscribers (e.g. useLiveMeters composable) can register a
  // callback to be invoked synchronously on every WS frame for sub-frame
  // smoothing if they need it.
  type MetersSubscriber = (m: MetersBroadcast) => void;
  const metersSubscribers = new Set<MetersSubscriber>();
  function onMeters(cb: MetersSubscriber): () => void {
    metersSubscribers.add(cb);
    return () => metersSubscribers.delete(cb);
  }

  // Spectrum analyser (the channel view's EQ graph). One bus per window: the
  // server sends {type:'analyser', busId, fLo, fHi, pre[], post[]} frames for
  // it at the meter rate, to this connection only. Re-sent on every connect,
  // because a subscription is per connection and a reconnect is a new one.
  type AnalyserFrame = { busId: string; fLo: number; fHi: number; pre: number[]; post: number[] };
  type AnalyserSubscriber = (f: AnalyserFrame) => void;
  const analyserSubscribers = new Set<AnalyserSubscriber>();
  let analyserBusId: string | null = null;
  function onAnalyser(cb: AnalyserSubscriber): () => void {
    analyserSubscribers.add(cb);
    return () => analyserSubscribers.delete(cb);
  }
  function setAnalyser(busId: string | null) {
    if (busId === analyserBusId) return;
    analyserBusId = busId;
    wsSend({ type: 'set_analyser', busId });
  }

  // Subscribers for cue transport-state transitions emitted by the server.
  // Payload: { cue_id, transport (0=Stopped,1=Playing,2=FadingIn,3=FadingOut), playhead_seconds }
  type CueStatePayload = { cue_id: string; transport: number; playhead_seconds: number };
  type CueStateSubscriber = (s: CueStatePayload) => void;
  const cueStateSubscribers = new Set<CueStateSubscriber>();
  function onCueState(cb: CueStateSubscriber): () => void {
    cueStateSubscribers.add(cb);
    return () => cueStateSubscribers.delete(cb);
  }

  // Subscribers for the server's playback_snapshot message — sent once on
  // every (re)connect so the client can rebuild its idea of what's playing,
  // what's "Up Next", and any active preview without waiting for the next
  // transport edge to fire.
  type PlaybackSnapshot = {
    cues: Array<{ cue_id: string; transport: number; playhead_seconds: number }>;
    next_item_uuid: string;
    preview: { item_uuid: string; cue_id: string };
    master_bus?: { channels: number; preview_l: number; preview_r: number };
  };
  type PlaybackSnapshotSubscriber = (s: PlaybackSnapshot) => void;
  const playbackSnapshotSubscribers = new Set<PlaybackSnapshotSubscriber>();
  function onPlaybackSnapshot(cb: PlaybackSnapshotSubscriber): () => void {
    playbackSnapshotSubscribers.add(cb);
    return () => playbackSnapshotSubscribers.delete(cb);
  }

  // Subscribers notified when the socket comes back *after* the connection was
  // declared lost. Distinct from a plain `connected` watch, which also fires on
  // the first connect of the session.
  type ReconnectedSubscriber = () => void;
  const reconnectedSubscribers = new Set<ReconnectedSubscriber>();
  function onReconnected(cb: ReconnectedSubscriber): () => void {
    reconnectedSubscribers.add(cb);
    return () => reconnectedSubscribers.delete(cb);
  }

  // Subscribers for multi-client doc_patch fan-out events.
  // Payload: { type: 'doc_patch', op: 'item_added'|'item_updated'|... , ... }
  type DocPatchSubscriber = (p: any) => void;
  const docPatchSubscribers = new Set<DocPatchSubscriber>();
  function onDocPatch(cb: DocPatchSubscriber): () => void {
    docPatchSubscribers.add(cb);
    return () => docPatchSubscribers.delete(cb);
  }

  // D12 — legacy-project migration banner. Pure client view state: the server
  // only tells us a migration *happened* (once, via the doc_patch broadcast
  // below); whether the banner is still showing in this window is local, so
  // it can be dismissed independently per client (D17 requires every
  // connected window to see it fire, not that they agree on dismissal).
  // null = no banner to show. Set fresh on every project_migrated broadcast
  // (even if a previous one was dismissed) so a later migration re-alerts.
  type MigrationBannerState = {
    itemsToMain: number;
    busesFromDeviceOverride: number;
    mainOutputMigrated: boolean;
    previewDeviceMigrated: boolean;
    ltcDeviceMigrated: boolean;
    rolesMigrated: boolean;
    sendsDropped: number;
  };
  const migrationBanner = ref<MigrationBannerState | null>(null);
  function dismissMigrationBanner() {
    migrationBanner.value = null;
  }

  // ---- WebSocket ----------------------------------------------------
  let ws: WebSocket | null = null;
  let reconnectTimer: ReturnType<typeof setTimeout> | null = null;
  let reconnectDelay = 1500;         // start higher; backs off to 10 s
  // True after the *very first* successful onopen for this session. Used to
  // skip the expensive triple-fetch (cues, mixers, devices) on every reconnect
  // — those don't change just because the WS bounced.
  let hasEverConnected = false;
  // Count of consecutive failed reconnect attempts. Resets on every onopen.
  // Informational only (surfaced in the modal) — the "we're really down"
  // decision is time-based, see below.
  const failedReconnectAttempts = ref(0);
  // True once we've decided the server is gone. Cleared on a successful
  // reconnect. UI binds to this to show the connection-lost modal and to
  // freeze every control that would otherwise mutate unreachable state.
  const connectionLost = ref(false);
  // Grace period before we shout about it. A WS bounce that heals inside this
  // window is invisible to the operator; anything longer gets the modal.
  // Time-based rather than attempt-based so the delay is predictable no matter
  // where the exponential backoff happens to be.
  const CONNECTION_LOST_DELAY_MS = 3000;
  let connectionLostTimer: ReturnType<typeof setTimeout> | null = null;

  function armConnectionLostTimer() {
    if (connectionLostTimer || connectionLost.value) return;
    connectionLostTimer = setTimeout(() => {
      connectionLostTimer = null;
      if (!connected.value) connectionLost.value = true;
    }, CONNECTION_LOST_DELAY_MS);
  }

  function clearConnectionLostTimer() {
    if (connectionLostTimer) {
      clearTimeout(connectionLostTimer);
      connectionLostTimer = null;
    }
  }

  function scheduleReconnect() {
    if (reconnectTimer) return;
    reconnecting.value = true;
    reconnectTimer = setTimeout(() => {
      reconnectTimer = null;
      reconnectDelay = Math.min(reconnectDelay * 2, 10000);
      connect();
    }, reconnectDelay);
  }

  // Force an immediate reconnect attempt, resetting the backoff so the retry
  // happens now instead of up to 10 s from now. Used by the Reconnect button.
  // Deliberately does NOT clear `connectionLost`: the modal stays up until we
  // are actually back, otherwise a failed retry would flash the UI open and
  // then re-lock it a moment later.
  function forceReconnect() {
    if (reconnectTimer) { clearTimeout(reconnectTimer); reconnectTimer = null; }
    reconnectDelay = 1500;
    failedReconnectAttempts.value = 0;
    disconnect();
    connect();
  }

  function connect() {
    if (ws && (ws.readyState === WebSocket.OPEN || ws.readyState === WebSocket.CONNECTING)) {
      return;
    }
    // A server that will refuse the handshake is not a server to keep dialling.
    // Without this the client would back off and retry forever against a 401,
    // which the operator sees as "the server is down" — the wrong diagnosis and
    // one no amount of waiting fixes. The login screen calls connect() again.
    if (needsLogin.value || needsPairing.value) {
      reconnecting.value = false;
      clearConnectionLostTimer();
      return;
    }
    // First connect of the session, and we have not yet asked what this server
    // expects. Ask, then come back — checkAuth() is the only thing that can
    // tell an unauthenticated server apart from an unreachable one.
    if (!authChecked.value) {
      void checkAuth().then(() => { if (!needsLogin.value && !needsPairing.value) connect(); });
      return;
    }
    try {
      // eslint-disable-next-line no-console
      console.log('[liveplay] connecting to', wsUrl.value);
      ws = new WebSocket(wsUrl.value);
    } catch (e) {
      lastError.value = String(e);
      // eslint-disable-next-line no-console
      console.error('[liveplay] WebSocket constructor threw:', e);
      scheduleReconnect();
      return;
    }

    ws.onopen = () => {
      connected.value = true;
      reconnecting.value = false;
      reconnectDelay = 1500;
      lastError.value = null;
      failedReconnectAttempts.value = 0;
      clearConnectionLostTimer();
      const wasLost = connectionLost.value;
      connectionLost.value = false;
      // Fires only on a recovery, never on the very first connect. Subscribers
      // (useConnectionGuard) use this to verify the server still holds the
      // session we think it does — a restarted server accepts the socket but
      // has forgotten the project.
      if (wasLost) {
        for (const cb of reconnectedSubscribers) {
          try { cb(); } catch (e) { console.warn('[liveplay] reconnect handler threw:', e); }
        }
      }
      // Only refresh REST-backed catalogues on the very first connection.
      // Reconnects (e.g. transient Crow WS close-frame issues) don't change
      // those tables, so re-fetching every time produced a request storm
      // that masked any actual UI work.
      // Always re-check whether we're talking to a server on this same
      // machine — the URL might look remote (LAN IP) but route to loopback,
      // and /api/whoami is the only authoritative answer.
      void refreshIsLocalServer();
      if (analyserBusId) wsSend({ type: 'set_analyser', busId: analyserBusId });
      if (!hasEverConnected) {
        hasEverConnected = true;
        void Promise.allSettled([fetchCues(), fetchMixerChannels(), fetchDevices(), fetchBuses()]);
      } else {
        // On reconnect, the server's playback_snapshot (sent immediately
        // after the WS open) covers transport/up-next/preview state, but
        // the project document itself may have been mutated by another
        // client while we were offline. Refetch the cue catalogue so any
        // cues added in the meantime show up; subscribers (useProject)
        // can listen on onPlaybackSnapshot to do a header re-sync as well.
        void fetchCues().catch(() => {});
      }
    };

    ws.onclose = (event) => {
      // A policy close means this session needs authorization again.
      if (event.code === 1008) authChecked.value = false;
      const wasConnected = connected.value;
      connected.value = false;
      // Count pre-handshake closes — the socket bounced straight to close
      // without an onopen in between. Purely for display in the modal.
      if (!wasConnected && hasEverConnected) failedReconnectAttempts.value++;
      // Start (or keep) the grace-period countdown to the "connection lost"
      // lockout. Only meaningful once we've had a connection to lose: at cold
      // boot the welcome screen is the right place to notice a dead server,
      // not a modal over an empty app.
      if (hasEverConnected) armConnectionLostTimer();
      scheduleReconnect();
    };

    ws.onerror = (ev) => {
      lastError.value = 'WebSocket error';
      // onerror is followed by onclose; reconnection happens there.
      void ev;
    };

    ws.onmessage = (ev) => {
      let payload: any;
      try { payload = JSON.parse(ev.data); } catch { return; }
      if (!payload || typeof payload !== 'object' || !payload.type) return;

      switch (payload.type) {
        case 'meters': {
          meters.value = payload as MetersBroadcast;
          for (const cb of metersSubscribers) cb(payload as MetersBroadcast);
          break;
        }
        case 'analyser': {
          for (const cb of analyserSubscribers) cb(payload as AnalyserFrame);
          break;
        }
        case 'playback_snapshot': {
          // Update each known cue's transport in place so any UI bound to
          // `cues[i].transport` repaints. The cue may not be in the local
          // list yet on a cold reconnect — that's handled by the broader
          // refetch below, which re-runs the catalogue fetches and then
          // a second snapshot is applied as cue_state edges resume.
          const snap = payload as PlaybackSnapshot;
          for (const c of snap.cues ?? []) {
            const idx = cues.value.findIndex(x => x.id === c.cue_id);
            if (idx >= 0) {
              cues.value[idx].transport = c.transport as any;
              cues.value[idx].playhead_seconds = c.playhead_seconds;
            }
            // Also fire as a synthetic cue_state event so subscribers
            // (useAudioEngine) see "Playing" for items the snapshot lists.
            for (const cb of cueStateSubscribers) cb(c);
          }
          // Restore per-output-channel gains from snapshot.
          for (const g of (snap as any).output_channel_gains ?? []) {
            outputChannelGains.value[g.channel] = g.db;
          }
          // Adopt the server's master-bus geometry. Absent on older servers,
          // in which case the 32-wide defaults stay in place.
          if (snap.master_bus) {
            masterBus.value = {
              channels:  snap.master_bus.channels,
              previewL:  snap.master_bus.preview_l,
              previewR:  snap.master_bus.preview_r,
            };
          }
          for (const cb of playbackSnapshotSubscribers) cb(snap);
          break;
        }
        case 'cue_state': {
          // Mutate only the changed properties rather than replacing the whole
          // object.  Replacing triggers Vue to invalidate every component that
          // holds a reference to the old cue object; in-place mutation lets Vue
          // track the narrower `transport` / `playhead_seconds` dependencies
          // and avoids a broad re-render cascade across all PlaylistItems.
          const idx = cues.value.findIndex(c => c.id === payload.cue_id);
          if (idx >= 0) {
            cues.value[idx].transport        = payload.transport;
            cues.value[idx].playhead_seconds = payload.playhead_seconds;
          }
          // Notify subscribers (e.g. useAudioEngine cleans up activeCues on stop).
          for (const cb of cueStateSubscribers) cb(payload as CueStatePayload);
          break;
        }
        case 'doc_patch': {
          // Another client changed the mixer — refetch so this one converges.
          // The payload carries the definitions, but not the resolved item
          // membership, which only the server can compute.
          if (payload.op === 'buses_patched') void fetchBuses();
          // A remapped output can silently change `bound` on any bus whose
          // output targets it (D10 — bound is server-computed; the server's
          // PUT /api/outputs rewires affected buses but does not also emit
          // buses_patched). Refetch so a strip's warn state clears without
          // needing a reload.
          if (payload.op === 'outputs_changed') void fetchBuses();
          if (payload.op === 'remote_changed') {
            remoteEnabled.value = !!payload.enabled;
            remoteRevision.value++;   // a device paired or was revoked, too
            // A tunnel opened or closed: a phone learns its address here.
            if (IN_BROWSER) void checkPairing();
          }
          // D12/D17 — a legacy project (pre-mixer-buses) was just migrated on
          // load. The server sends this once, to every connected client, only
          // when something actually migrated (a reload of an already-migrated
          // doc broadcasts nothing) — so this fires for windows that didn't
          // even issue the load that triggered it. Counts arrive flat on the
          // frame, not nested under a `migration` key.
          if (payload.op === 'project_migrated') {
            const m: MigrationBannerState = {
              itemsToMain: Number(payload.itemsToMain) || 0,
              busesFromDeviceOverride: Number(payload.busesFromDeviceOverride) || 0,
              mainOutputMigrated: !!payload.mainOutputMigrated,
              previewDeviceMigrated: Number(payload.previewDeviceMigrated) > 0,
              ltcDeviceMigrated: Number(payload.ltcDeviceMigrated) > 0,
              rolesMigrated: !!payload.rolesMigrated,
              sendsDropped: Number(payload.sendsDropped) || 0,
            };
            // `userPrefsMigrated` on its own is deliberately NOT a banner: the
            // theme and meter preferences moving into the person's profile
            // changes nothing about how the show sounds, and "Open Mixer" is
            // no answer to it. Raising it anyway is what made the banner
            // reappear after every save of an older project.
            const soundChanged = m.itemsToMain > 0 || m.busesFromDeviceOverride > 0 ||
              m.mainOutputMigrated || m.previewDeviceMigrated || m.ltcDeviceMigrated ||
              m.rolesMigrated || m.sendsDropped > 0;
            if (soundChanged) migrationBanner.value = m;
            void fetchBuses();
          }
          // PFL isn't in the document, so it arrives as its own op and is
          // applied in place. A refetch would work too, but PFL is pressed
          // while something is playing and the whole bus list is the last
          // thing worth re-pulling at that moment.
          if (payload.op === 'bus_pfl_changed' && typeof payload.id === 'string') {
            const b = buses.value.find(x => x.id === payload.id);
            if (b) b.pfl = !!payload.pfl;
          }
          if (payload.op === 'bus_pfl_cleared') {
            for (const b of buses.value) b.pfl = false;
          }
          // Same story as PFL: live monitoring state, its own op, applied in
          // place so a second mixer window agrees about what the phones are
          // doing. It lands on whichever bus holds the preview role (D33),
          // not on a fixed id — the role can move.
          if (payload.op === 'monitor_mono_changed') {
            const mon = buses.value.find(x => x.preview);
            if (mon) mon.monoCheck = !!payload.mono;
          }
          // Handle output_channel_gain_changed locally before fanning out.
          if (payload.op === 'output_channel_gain_changed' &&
              typeof payload.channel === 'number' &&
              typeof payload.db === 'number') {
            outputChannelGains.value = {
              ...outputChannelGains.value,
              [payload.channel]: payload.db,
            };
          }
          // This connection's meter rate, echoed back with what the server
          // actually granted after clamping to its own tick rate. Tracked here
          // rather than in the control, so the Server pane shows what is
          // happening rather than what was asked for — a request for 60 Hz
          // against a 30 Hz server is honoured as far as 30, not refused.
          if (payload.op === 'meter_hz_changed' && typeof payload.hz === 'number') {
            meterHz.value = payload.hz;
          }
          // Multi-client mirror: another client (or the local mutator
          // itself) just changed something. Hand off to subscribers
          // (useProject installs one that applies the patch under
          // isHydrating so the local diff-watcher doesn't echo it back).
          // One subscriber that throws must not keep the frame from the rest.
          for (const cb of docPatchSubscribers) {
            try { cb(payload); } catch (err) { console.error('[liveplay] doc_patch subscriber failed', err); }
          }
          break;
        }
        case 'pong':
          break;
        case 'error':
          lastError.value = String(payload.message || 'server error');
          break;
      }
    };
  }

  function disconnect() {
    if (reconnectTimer) {
      clearTimeout(reconnectTimer);
      reconnectTimer = null;
    }
    // An intentional teardown isn't a lost connection. Any in-flight grace
    // period is void; a genuine failure after this re-arms it from onclose.
    clearConnectionLostTimer();
    if (ws) {
      ws.onopen = ws.onclose = ws.onerror = ws.onmessage = null;
      try { ws.close(); } catch {}
      ws = null;
    }
    connected.value = false;
    reconnecting.value = false;
  }

  function wsSend(payload: object) {
    const body = JSON.stringify(payload);
    if (ws && ws.readyState === WebSocket.OPEN) {
      // eslint-disable-next-line no-console
      console.log('[liveplay] WS send:', body);
      ws.send(body);
    } else {
      // Loudly flag — silent drops are the most painful class of WS bug.
      const state = ws ? ws.readyState : 'no-ws';
      // eslint-disable-next-line no-console
      console.warn('[liveplay] WS send DROPPED (readyState=' + state + '):', body);
    }
  }

  // ---- Transport (WS — low-latency) ---------------------------------
  function play(cue: CueId)             { wsSend({ type: 'play',     cue_id: cue }); }
  function stop(cue: CueId)             { wsSend({ type: 'stop',     cue_id: cue }); }
  // Stop Current Cue (#87): the server decides which cue that is (the one
  // fired last that is still on air), so a key, a MIDI note and Companion agree.
  function stopCurrent(fadeMs?: number) {
    wsSend(fadeMs === undefined
      ? { type: 'stop_current' }
      : { type: 'stop_current', fade_ms: fadeMs });
  }

  // Omit fadeMs to let the server apply the project-wide Stop All fade
  // (settings.stopAllFadeMs, default 1000 ms). Pass a number (incl. 0 for an
  // instant panic) to override it for this call.
  function stopAll(fadeMs?: number) {
    wsSend(fadeMs === undefined
      ? { type: 'stop_all' }
      : { type: 'stop_all', fade_ms: fadeMs });
  }
  function setGainDb(cue: CueId, db: number)
                                        { wsSend({ type: 'gain', cue_id: cue, db }); }
  function setFade(cue: CueId, inMs: number, outMs: number)
                                        { wsSend({ type: 'fade', cue_id: cue,
                                                   in_ms: inMs, out_ms: outMs }); }
  function ping()                       { wsSend({ type: 'ping' }); }

  // ---- REST helpers -------------------------------------------------
  function authHeader(): Record<string, string> {
    return authToken.value ? { Authorization: `Bearer ${authToken.value}` } : {};
  }

  // Ask the server what posture it is in, and whether the token we hold is
  // still good. Public on the server side, so it works before we have anything
  // to present — which is the point: a client cannot know whether to show a
  // login until it has asked, and requiring a login to ask would be a loop.
  async function checkAuth(): Promise<void> {
    try {
      const res = await fetch(httpBase.value + '/api/auth/status');
      if (!res.ok) throw new Error(String(res.status));
      const s = await res.json();
      authRequired.value = !!s.authRequired;
      needsSetup.value   = !!s.setupRequired;
      // Kept so the Accounts pane can tell the two OPEN postures apart. They
      // look identical through `authRequired` alone and mean opposite things:
      // zero accounts is a fresh installation nobody has set up, while accounts
      // with no login required is somebody's explicit choice — and an operator
      // seeing a list of accounts would otherwise reasonably assume a password
      // was being asked for.
      authUserCount.value = Number(s.userCount) || 0;
    } catch {
      // Unreachable server. Deliberately NOT treated as "needs a login": the
      // reconnect machinery already handles a server that isn't there, and
      // showing a password box for a network fault would be a lie about the
      // cause. Leave the posture as it was and let connect() retry.
      authChecked.value = true;
      return;
    }

    if (!authRequired.value) {
      // No accounts on this server. Anything we are holding is inert, and
      // keeping it would send a stale credential to a server that never asked.
      needsLogin.value = false;
      authUser.value   = null;
      // …except a paired-device token, if phone remote is on: then the
      // server's answer decides whether this browser must pair first.
      await checkPairing();
      authChecked.value = true;
      return;
    }
    remoteEnabled.value = false;
    needsPairing.value  = false;

    if (!authToken.value) {
      needsLogin.value = true;
      authChecked.value = true;
      return;
    }

    // We have a token and the server wants one — check it is still honoured
    // before opening a socket that would only be refused.
    try {
      const res = await fetch(httpBase.value + '/api/auth/me', { headers: authHeader() });
      if (res.status === 401) { clearCredentials(); needsLogin.value = true; }
      else if (res.ok) {
        const me = await res.json();
        authUser.value   = me.user ?? null;
        needsLogin.value = false;
      }
    } catch { /* network — same reasoning as above */ }
    authChecked.value = true;
  }

  // Does this browser need to pair? Only ever true in a browser on another
  // device while the server's phone remote is on; the desktop app and this
  // machine are never asked.
  async function checkPairing(): Promise<void> {
    try {
      const res = await fetch(httpBase.value + '/api/remote/status', { headers: authHeader() });
      if (!res.ok) throw new Error(String(res.status));
      const s = await res.json();
      remoteEnabled.value = !!s.enabled;
      pinLength.value     = Number(s.pinLength) || 6;
      needsPairing.value  = !!s.pairingRequired;
      viaTunnel.value     = !!s.viaTunnel;
      tunnelUrl.value     = typeof s.tunnelUrl === 'string' ? s.tunnelUrl : null;
    } catch {
      // An older server without phone remote, or unreachable: nothing to pair.
      remoteEnabled.value = false;
      needsPairing.value  = false;
      tunnelUrl.value     = null;
    }
    if (pendingHandover) {
      const code = pendingHandover;
      pendingHandover = null;
      dropHandoverFromAddress();
      // Already paired on this address: the code is simply not needed.
      if (needsPairing.value) await redeem(code);
    }
  }

  // A one-time code (from the show computer's QR code, or handed over by this
  // phone on the venue Wi-Fi) for a device token at this address.
  async function redeem(code: string, deviceName = guessDeviceName()): Promise<boolean> {
    pairError.value = null;
    try {
      const res = await fetch(httpBase.value + '/api/remote/redeem', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ code, deviceName }),
      });
      const body = await res.json().catch(() => ({}));
      if (!res.ok) {
        pairError.value = res.status === 401 ? 'codeInvalid'
          : res.status === 429 ? 'codeLocked'
          : (body?.error || String(res.status));
        return false;
      }
      storeToken(body.token || '');
      needsPairing.value = false;
      hasEverConnected = false;
      disconnect();
      connect();
      return true;
    } catch (e) {
      pairError.value = String(e);
      return false;
    }
  }

  // Ask the server for a one-time code onto the tunnel's address. A paired
  // phone uses it to carry itself over; the show computer shows it as a QR
  // code. Throws with the server's reason on refusal.
  async function requestHandover(): Promise<RemoteHandover> {
    return rest<RemoteHandover>('/api/remote/handover', { method: 'POST', body: '{}' });
  }

  async function pair(pin: string, deviceName = guessDeviceName()): Promise<boolean> {
    pairError.value = null;
    try {
      const res = await fetch(httpBase.value + '/api/remote/pair', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ pin, deviceName }),
      });
      const body = await res.json().catch(() => ({}));
      if (!res.ok) {
        pairRetryAfter.value = Number(body?.retryAfter) ||
                               Number(res.headers.get('Retry-After')) || 0;
        pairError.value = res.status === 429 ? 'locked'
          : res.status === 401 ? 'wrong'
          : (body?.error || String(res.status));
        return false;
      }
      pairRetryAfter.value = 0;
      storeToken(body.token || '');
      needsPairing.value = false;
      // The socket carries the credential in its URL: reopen it with it.
      hasEverConnected = false;
      disconnect();
      connect();
      return true;
    } catch (e) {
      pairError.value = String(e);
      return false;
    }
  }

  async function login(name: string, password: string): Promise<boolean> {
    authError.value = null;
    try {
      const res = await fetch(httpBase.value + '/api/auth/login', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name, password }),
      });
      const body = await res.json().catch(() => ({}));
      if (!res.ok) {
        // The server's wording, not ours: it is the side that knows whether
        // this was a bad password or a throttled address, and inventing a
        // message here would eventually contradict it.
        authError.value = body?.error || `${res.status}`;
        return false;
      }
      storeToken(body.token || '');
      authUser.value     = body.user ?? null;
      authRequired.value = true;
      needsSetup.value   = false;
      needsLogin.value   = false;
      // The socket carries the token in its URL, so an existing one is now
      // stale. Tear it down and let it come back with the credential.
      hasEverConnected = false;
      disconnect();
      connect();
      return true;
    } catch (e) {
      authError.value = String(e);
      return false;
    }
  }

  // Create the very first account on a server that has none. The server
  // forces it to administrator and starts requiring authentication from that
  // moment, so this logs in immediately afterwards rather than leaving the
  // client anonymous against a server that has just closed.
  async function setupFirstUser(name: string, password: string): Promise<boolean> {
    authError.value = null;
    try {
      const res = await fetch(httpBase.value + '/api/users', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name, password, role: 'admin' }),
      });
      const body = await res.json().catch(() => ({}));
      if (!res.ok) { authError.value = body?.error || `${res.status}`; return false; }
    } catch (e) {
      authError.value = String(e);
      return false;
    }
    return login(name, password);
  }

  function logout() {
    disconnect();
    clearCredentials();
    needsLogin.value = true;
  }

  async function rest<T = any>(path: string, init?: RequestInit): Promise<T> {
    const url = httpBase.value + path;
    // eslint-disable-next-line no-console
    console.log('[liveplay] rest start:', init?.method || 'GET', url);
    // The credential this request goes out with. A 401 is about that one only.
    const sentToken = authToken.value;
    let res: Response;
    try {
      res = await fetch(url, {
        ...init,
        // Merged after the spread, not before, so a caller passing its own
        // headers (the multipart upload does) cannot accidentally drop the
        // credential and get a 401 it has no way to explain.
        headers: {
          'Content-Type': 'application/json',
          ...(init?.headers as Record<string, string> | undefined),
          ...authHeader(),
        },
      });
    } catch (e) {
      // eslint-disable-next-line no-console
      console.error('[liveplay] rest fetch threw:', e);
      throw e;
    }
    // eslint-disable-next-line no-console
    console.log('[liveplay] rest headers:', res.status, res.statusText, 'for', url);
    if (res.status === 401 && sentToken !== authToken.value) {
      // Sent before this browser paired or signed in, answered after: the
      // refusal is about a credential it no longer holds, so it must not
      // throw away the new one. (Through the tunnel every request needs the
      // token, and one that set out a moment before the hand-over code was
      // redeemed used to sign the phone straight out again.)
      throw new Error('401 — sent before the current credential');
    }
    if (res.status === 401 && remoteEnabled.value && !authRequired.value) {
      // Not an account problem: this browser's pairing was withdrawn (signed
      // out on the desktop, or the pairing expired). Ask for the PIN again.
      storeToken('');
      needsPairing.value = true;
      disconnect();
      throw new Error('401 — pair this device');
    }
    if (res.status === 401) {
      // The token expired, was revoked, or belongs to a server that has since
      // been re-provisioned. Whatever the cause, holding on to it only makes
      // every later call fail the same way — drop it and show the login.
      authRequired.value = true;
      clearCredentials();
      throw new Error('401 — authentication required');
    }
    if (!res.ok) {
      const text = await res.text().catch(() => res.statusText);
      throw new Error(`${res.status} ${res.statusText} — ${text}`);
    }
    let parsed: T;
    try {
      parsed = await (res.json() as Promise<T>);
    } catch (e) {
      // eslint-disable-next-line no-console
      console.error('[liveplay] rest json() failed for', url, ':', e);
      throw e;
    }
    // eslint-disable-next-line no-console
    console.log('[liveplay] rest done:', url);
    return parsed;
  }

  async function fetchCues() {
    cues.value = await rest<ServerCue[]>('/api/cues');
  }
  async function fetchMixerChannels() {
    mixerChannels.value = await rest<ServerMixerChannel[]>('/api/mixers');
  }
  async function fetchDevices() {
    devices.value = await rest<ServerDeviceInfo[]>('/api/devices');
  }
  async function fetchProject() {
    return rest<any>('/api/project');
  }
  // Lightweight header — everything except the items tree. Used by the
  // "open project" flow so the workspace shell paints before the items
  // array has even started downloading.
  async function fetchProjectHeader() {
    return rest<{
      name: string;
      version: string;
      folderPath: string;
      createdAt: string;
      lastModified: string;
      theme: any;
      settings: any;
      cartItems: any[];
      cartSlotKeys: any;
      playbackKeys: any;
      cartOnlyItems: any[];
      // Absent from a server that predates events (#84).
      eventConnections?: EventConnection[];
      itemCount: number;
      hasOpenProject: boolean;
      server: { projectFilePath: string; mediaRoot: string;
                audioLoading: boolean; audioLoaded: number; audioTotal: number };
    }>('/api/project/header');
  }
  // Paged items. Caller drives the loop; we keep this stateless so it
  // composes with the open-project streaming logic in useProject.
  async function fetchProjectItemsPage(offset = 0, limit = 100) {
    return rest<{
      offset: number; limit: number; total: number; items: any[];
    }>(`/api/project/items?offset=${offset}&limit=${limit}`);
  }
  async function fetchProjectProgress() {
    return rest<{ loading: boolean; loaded: number; total: number }>(
      '/api/project/progress');
  }
  async function loadProjectFromPath(path: string) {
    return rest<any>('/api/project/load', {
      method: 'POST',
      body: JSON.stringify({ path }),
    }).then(p => { fetchCues(); fetchMixerChannels(); return p; });
  }
  async function loadProjectFromDocument(document: any) {
    return rest<any>('/api/project/load', {
      method: 'POST',
      body: JSON.stringify({ document }),
    }).then(p => { fetchCues(); fetchMixerChannels(); return p; });
  }
  async function saveProjectTo(path?: string, document?: any) {
    // Authoritative-save: when the caller provides the latest document, send
    // it along so the server replaces its in-memory copy (and re-mirrors per-
    // cue properties to the audio engine) before writing to disk. Belt-and-
    // suspenders against the granular item-diff watcher missing an edit and
    // letting the file save with stale fades / volume / behaviour values.
    const body: Record<string, any> = {};
    if (path) body.path = path;
    if (document) body.document = document;
    return rest<any>('/api/project/save', {
      method: 'POST',
      body: JSON.stringify(body),
    });
  }
  async function repairProject(): Promise<{ repaired: boolean; issues: string[] }> {
    return rest<any>('/api/project/repair', { method: 'POST', body: '{}' });
  }
  // Close the project on the server (reset to no-project state). Mirrors the
  // local closeProject() in useProject so the server doesn't keep playing /
  // holding a project we've dismissed.
  async function closeProjectOnServer(): Promise<{ closed: boolean }> {
    return rest<any>('/api/project/close', { method: 'POST', body: '{}' });
  }

  // True when the configured server is running on this same machine. Used
  // by import/export flows to decide whether to show the dual-dialog choice
  // (server vs. this computer) — picking files from "this computer" is
  // meaningless when the server IS this computer.
  //
  // We can't rely on hostname alone: the user may connect to a server on
  // their own machine via its LAN IP (192.168.x.x) instead of localhost.
  // The authoritative answer comes from /api/whoami, which reports back
  // whether the server saw the request arrive on its loopback interface.
  // The reactive `isLocalServer` ref is updated on every reconnect.
  const isLocalServer = ref<boolean>(false);

  // Synchronous loopback-hostname check as a fast-path — used as the
  // initial value before /api/whoami answers, and as the fallback when the
  // server isn't reachable yet.
  function urlLooksLocal(url: string): boolean {
    try {
      const h = new URL(url).hostname.toLowerCase();
      return h === 'localhost' || h === '127.0.0.1' || h === '::1' || h === '[::1]';
    } catch { return false; }
  }
  isLocalServer.value = !IN_BROWSER && urlLooksLocal(serverUrl.value);

  async function refreshIsLocalServer(): Promise<void> {
    // A browser has no native file dialogs, so "local" (which offers them) is
    // never true for it — and behind a same-machine proxy the server's
    // loopback test would say it is.
    if (IN_BROWSER) { isLocalServer.value = false; return; }
    try {
      const r = await rest<{ clientIp: string; isLocal: boolean }>('/api/whoami');
      isLocalServer.value = !!r.isLocal;
    } catch {
      // Network blip — fall back to URL heuristic so we still have an answer.
      isLocalServer.value = urlLooksLocal(serverUrl.value);
    }
  }

  // Package a project folder server-side into a .lpa archive.
  //  * outputPath set → archive written there on the server; no download token.
  //  * outputPath empty → archive staged in server temp dir; response carries
  //    a one-shot download token the client redeems via downloadArchive().
  async function exportProjectArchive(folderPath: string, projectName?: string,
                                      outputPath?: string) {
    return rest<{
      archivePath: string;
      size: number;
      downloadToken?: string;
      downloadFilename?: string;
    }>('/api/project/export', {
      method: 'POST',
      body: JSON.stringify({
        folderPath,
        projectName: projectName ?? '',
        outputPath:  outputPath  ?? '',
      }),
    });
  }

  // Redeem a one-shot download token and return the .lpa bytes as a Blob.
  // The server deletes the temp file after streaming, so a token is single-use.
  async function downloadArchive(token: string): Promise<Blob> {
    // The ?token= here is the one-shot download capability, not the session
    // credential — the route needs both, so the Authorization header goes on
    // as well. (These three multipart/binary calls sit outside rest(), so each
    // has to carry the header itself.)
    const res = await fetch(httpBase.value + '/api/file/download?token=' +
                            encodeURIComponent(token), { headers: authHeader() });
    if (!res.ok) {
      const text = await res.text().catch(() => res.statusText);
      throw new Error(`download failed: ${res.status} ${text}`);
    }
    return await res.blob();
  }

  // Upload a .lpa archive from the client and have the server extract it
  // into `extractPath` (server-side absolute path).
  async function importProjectArchiveUpload(file: File | Blob,
                                            extractPath: string,
                                            filename?: string) {
    const fd = new FormData();
    fd.append('file', file, filename ?? (file as File).name ?? 'import.lpa');
    fd.append('extractPath', extractPath);
    const res = await fetch(httpBase.value + '/api/project/import', {
      method: 'POST',
      headers: authHeader(),   // no Content-Type: the browser sets the boundary
      body: fd,
    });
    if (!res.ok) {
      const text = await res.text().catch(() => res.statusText);
      throw new Error(`import upload failed: ${res.status} ${text}`);
    }
    return res.json() as Promise<{
      extractPath: string;
      projectFiles: string[];
    }>;
  }

  // Have the server extract a .lpa archive that already exists on its
  // filesystem (chosen via the server file browser).
  async function importProjectArchiveFromServer(archivePath: string,
                                                extractPath: string) {
    return rest<{ extractPath: string; projectFiles: string[] }>(
      '/api/project/import',
      {
        method: 'POST',
        body: JSON.stringify({ archivePath, extractPath }),
      });
  }
  // PUT the full project document. Server replaces in-memory state and
  // re-mirrors audio items into the engine.
  async function replaceProjectDocument(document: any) {
    return rest<any>('/api/project/document', {
      method: 'PUT',
      body: JSON.stringify(document),
    }).then(p => { fetchCues(); fetchMixerChannels(); return p; });
  }

  // ---- Item CRUD (server is the source of truth for project state) ----
  // `cartOnly` routes the item into the server document's separate
  // cartOnlyItems array (cart slots), not the playlist tree — keeping the two
  // lists distinct while still registering the cue with the engine.
  async function addProjectItem(item: any, parentUuid: string = '', cartOnly: boolean = false) {
    return rest<any>('/api/project/items', {
      method: 'POST',
      body: JSON.stringify({ item, parentUuid, cartOnly }),
    }).then(p => { fetchCues(); return p; });
  }
  async function updateProjectItem(uuid: string, patch: any) {
    return rest<any>(`/api/project/items/${encodeURIComponent(uuid)}`, {
      method: 'PATCH',
      body: JSON.stringify(patch),
    });
  }
  async function removeProjectItem(uuid: string) {
    return rest<any>(`/api/project/items/${encodeURIComponent(uuid)}`, {
      method: 'DELETE',
    }).then(p => { fetchCues(); return p; });
  }
  async function reorderProjectItems(uuids: string[], parentUuid: string = '') {
    return rest<any>('/api/project/items/reorder', {
      method: 'POST',
      body: JSON.stringify({ uuids, parentUuid }),
    });
  }

  // Transport by item uuid (preferred over cue_id — preserves duckingBehavior
  // and inPoint semantics on the server side). The server routes `play` for
  // a group uuid through trigger_item so group startBehavior fires.
  function playItem(uuid: string)  { wsSend({ type: 'play', item_uuid: uuid }); }
  // Omit fadeMs for the item's own manual-stop fade; a number (0 = cut)
  // overrides it for this one stop.
  function stopItem(uuid: string, fadeMs?: number) {
    wsSend(fadeMs === undefined
      ? { type: 'stop', item_uuid: uuid }
      : { type: 'stop', item_uuid: uuid, fade_ms: Math.max(0, Math.round(fadeMs)) });
  }
  // Live level of an item's engine cue, without touching the document: the
  // per-cue fader sends this on every move and persists on release, so a
  // playing cue follows the drag instead of jumping when the mouse lets go.
  function setItemGainDb(uuid: string, db: number) {
    wsSend({ type: 'gain', item_uuid: uuid, db });
  }
  function pauseItem(uuid: string) { wsSend({ type: 'pause',  item_uuid: uuid }); }
  function resumeItem(uuid: string){ wsSend({ type: 'resume', item_uuid: uuid }); }
  // Tell the server which item to play when the currently-playing item's
  // end-behavior fires "next". Pass null to clear.
  function setNextItem(uuid: string | null) {
    wsSend({ type: 'set_next_item', item_uuid: uuid ?? '' });
  }

  // ---- Shared operator UI state --------------------------------------
  // Selection, Show Mode and the display locale live on the server so every
  // client and control surface (Bitfocus Companion) agrees on them. These
  // senders are fire-and-forget: the server echoes the change back as a
  // doc_patch, and that echo — not the local call — is what updates state.
  function setSelection(uuid: string | null) {
    wsSend({ type: 'set_selection', item_uuid: uuid ?? '' });
  }
  // The server keeps a step to one playlist tab (F-05): `tabId` names the tab
  // the sender is showing, and `scope: 'show'` crosses tabs instead.
  function stepSelection(delta: number, opts: { tabId?: string; scope?: 'tab' | 'show' } = {}) {
    wsSend({ type: 'select_step', delta,
             ...(opts.tabId ? { tabId: opts.tabId } : {}),
             ...(opts.scope ? { scope: opts.scope } : {}) });
  }
  // Omit `enabled` to toggle.
  function setShowMode(enabled?: boolean) {
    wsSend(enabled === undefined
      ? { type: 'set_show_mode' }
      : { type: 'set_show_mode', enabled });
  }
  function setServerLocale(locale: string) {
    wsSend({ type: 'set_locale', locale });
  }
  // How often THIS connection wants meter frames. 0 means "no preference" —
  // whatever the installation ticks at. The server clamps to its own rate and
  // replies with a meter_hz_changed doc_patch carrying what was actually
  // granted, which is why `meterHz` below tracks the reply rather than the
  // request: asking for 500 Hz is honoured as far as the server ticks, and the
  // control should show what is happening rather than what was typed.
  const meterHz = ref(0);
  function setMeterHz(hz: number) {
    wsSend({ type: 'set_meter_hz', hz });
  }
  // Low-latency seek over the WebSocket so scrub bars feel responsive. The
  // REST endpoint is still available for callers that want a guaranteed
  // ack (mostly tooling) — see seekItemREST below.
  function seekItem(uuid: string, seconds: number) {
    wsSend({ type: 'seek', item_uuid: uuid, seconds });
  }
  function seekCueId(cueId: string, seconds: number) {
    wsSend({ type: 'seek', cue_id: cueId, seconds });
  }
  async function seekItemREST(uuid: string, seconds: number) {
    return rest<any>(`/api/project/items/${encodeURIComponent(uuid)}/seek`, {
      method: 'POST',
      body: JSON.stringify({ seconds }),
    });
  }

  // Cart slot bindings.
  // Playlist tabs and cart pages: what exists. Every client is told.
  async function saveProjectTabs(body: { playlistTabs: unknown[]; cartPages: unknown[] }) {
    return rest<any>('/api/project/tabs', { method: 'PUT', body: JSON.stringify(body) });
  }

  // The position keys and the keys pinned to carts (F-03). The server answers
  // every client with cart_keys_changed.
  async function fetchCartKeys() {
    return rest<{ cartSlotKeys?: Record<string, any>; cartPinnedKeys?: Record<string, any> }>('/api/project/cart-keys');
  }
  async function saveCartKeys(body: { cartSlotKeys?: Record<string, unknown>; cartPinnedKeys?: Record<string, unknown> }) {
    return rest<any>('/api/project/cart-keys', { method: 'PUT', body: JSON.stringify(body) });
  }

  // Which tab and page this window shows, so another operator can follow it.
  function setClientView(view: { playlistTab: string; cartPage: string }) {
    wsSend({ type: 'set_view', ...view });
  }

  async function setCartSlot(slot: number, itemUuid: string) {
    return rest<any>('/api/project/cart', {
      method: 'POST',
      body: JSON.stringify({ slot, itemUuid }),
    });
  }
  async function clearCartSlot(slot: number) {
    return rest<any>(`/api/project/cart/${slot}`, { method: 'DELETE' });
  }

  // Preview (DJ-style pre-listening, rendered on the Preview bus).
  // `startSeconds` (source-file time) starts the audition there instead of at
  // the item's in-point: the Playback tab's "Preview from cursor".
  async function startPreview(itemUuid: string, startSeconds?: number) {
    const body: Record<string, unknown> = { itemUuid };
    if (typeof startSeconds === 'number' && Number.isFinite(startSeconds)) body.startSeconds = startSeconds;
    return rest<any>('/api/preview', {
      method: 'POST',
      body: JSON.stringify(body),
    });
  }
  async function stopPreview() {
    return rest<any>('/api/preview', { method: 'DELETE' });
  }
  async function fetchPreviewState() {
    return rest<{ active: boolean; itemUuid: string }>('/api/preview');
  }

  // Master gain (dB). Server is the authority — REST POST persists and
  // broadcasts to every client via master_gain_changed doc_patch.
  async function setMasterGainDb(db: number) {
    return rest<any>('/api/master/gain', {
      method: 'POST',
      body: JSON.stringify({ db }),
    });
  }
  async function fetchMasterGainDb() {
    return rest<{ db: number }>('/api/master/gain');
  }

  // Per-output-channel gain. Broadcasts output_channel_gain_changed to all clients.
  async function setOutputChannelGainDb(channel: number, db: number) {
    return rest<any>(`/api/master/channels/${channel}/gain`, {
      method: 'POST',
      body: JSON.stringify({ db }),
    });
  }

  // Reactive map of per-output-channel gains (channel index → dB).
  const outputChannelGains = ref<Record<number, number>>({});

  // Master-bus geometry, learned from the server's playback_snapshot. The bus
  // width is configurable at boot, so the preview pair is not always 30/31 —
  // the UI must place output meters from these values rather than assume. The
  // defaults below match a 32-wide bus so a pre-#5 server still renders right.
  const masterBus = ref<{ channels: number; previewL: number; previewR: number }>({
    channels: 32,
    previewL: 30,
    previewR: 31,
  });

  // ---- The signed-in operator's own preferences (U4) -----------------
  // Both act on whoever the token says we are — no user id crosses the wire,
  // so there is no way to ask for somebody else's. Both answer 409 when the
  // server has no accounts, which is not an error: it means these values have
  // no person to belong to and usePreferences keeps them locally instead.
  async function fetchPrefs(): Promise<any | null> {
    try {
      return await rest<any>('/api/prefs');
    } catch (e: any) {
      // 409 is the expected answer on an unauthenticated server and must not
      // look like a failure; anything else is worth seeing in the console.
      if (!String(e?.message ?? e).includes('409')) {
        console.warn('[server] GET /api/prefs failed:', e);
      }
      return null;
    }
  }
  async function patchPrefs(patch: any): Promise<any | null> {
    try {
      return await rest<any>('/api/prefs', {
        method: 'PATCH',
        body: JSON.stringify(patch),
      });
    } catch (e: any) {
      if (!String(e?.message ?? e).includes('409')) {
        console.warn('[server] PATCH /api/prefs failed:', e);
      }
      return null;
    }
  }

  // ---- The machine's own configuration (P3a) --------------------------
  // Administrators only. Both throw on refusal rather than swallowing it: a
  // settings form that silently fails to save is worse than one that says it
  // could not, and the 403 a locked server answers with is a real answer the
  // pane renders rather than an error to hide.
  // ---- Phone remote settings (this machine, or an administrator) -----
  // The answer carries the PIN; the server only gives it to this computer
  // (or an administrator), which is where the Settings pane runs.
  async function fetchRemote(): Promise<RemoteSettings> {
    return rest<RemoteSettings>('/api/remote');
  }
  async function patchRemote(patch: Partial<{ enabled: boolean; pin: string; trustProxy: boolean;
                                              allowedHosts: string[];
                                              tunnelHost: string | null }>): Promise<RemoteSettings> {
    return rest<RemoteSettings>('/api/remote', { method: 'PATCH', body: JSON.stringify(patch) });
  }
  async function revokeRemoteDevice(id: string): Promise<RemoteSettings> {
    return rest<RemoteSettings>(`/api/remote/devices/${encodeURIComponent(id)}`, { method: 'DELETE' });
  }
  async function revokeAllRemoteDevices(): Promise<RemoteSettings> {
    return rest<RemoteSettings>('/api/remote/devices', { method: 'DELETE' });
  }

  async function fetchServerConfig(): Promise<any> {
    return rest<any>('/api/server/config');
  }
  async function patchServerConfig(patch: any): Promise<any> {
    return rest<any>('/api/server/config', {
      method: 'PATCH',
      body: JSON.stringify(patch),
    });
  }

  // ---- Accounts (P3c) --------------------------------------------------
  // Administrators only, except createUser while the store is empty — that is
  // the bootstrap, and setupFirstUser above is the login screen's path through
  // the same route. Every one of these throws on refusal: the server has better
  // wording for "that name is taken" and "you cannot remove the last
  // administrator" than the pane could invent, and inventing one here would
  // eventually contradict it.
  async function fetchUsers(): Promise<any[]> {
    return rest<any[]>('/api/users');
  }
  async function createUser(name: string, password: string, role: string) {
    return rest<any>('/api/users', {
      method: 'POST',
      body: JSON.stringify({ name, password, role }),
    });
  }
  // `avatar: null` clears a picture, which is why the values may be null.
  async function updateUser(id: string, patch: Record<string, string | null>) {
    return rest<any>(`/api/users/${encodeURIComponent(id)}`, {
      method: 'PATCH',
      body: JSON.stringify(patch),
    });
  }
  async function deleteUser(id: string) {
    return rest<any>(`/api/users/${encodeURIComponent(id)}`, { method: 'DELETE' });
  }

  // The signed-in person's OWN picture. No id crosses the wire — like the
  // preferences routes, the server acts on whoever the token says we are, so
  // an operator can change their own face and nobody else's. Refused for an
  // API token and while authentication is off (there is no "own" then; the
  // pane uses updateUser in that posture, as it does for everything else).
  async function setOwnAvatar(dataUrl: string) {
    return rest<any>('/api/auth/me/avatar', {
      method: 'PUT',
      body: JSON.stringify({ avatar: dataUrl }),
    });
  }
  async function clearOwnAvatar() {
    return rest<any>('/api/auth/me/avatar', { method: 'DELETE' });
  }

  // Moving the account list between machines. Administrators only. The export
  // carries every password hash (never the session-signing secret), so the
  // caller should treat what comes back as sensitive.
  async function exportUsers(): Promise<any> {
    return rest<any>('/api/users/export');
  }
  async function importUsers(mode: 'merge' | 'replace', data: any): Promise<any> {
    return rest<any>('/api/users/import', {
      method: 'POST',
      body: JSON.stringify({ mode, data }),
    });
  }

  // ---- API tokens ------------------------------------------------------
  // The credential a Companion instance or a script carries. Administrators
  // only, and issuing one asks for the caller's own password: what is being
  // minted does not expire, and tokens here cross the LAN with no TLS, so a
  // sniffed session must not convert into permanent access. Same reasoning as
  // setAuthRequired above, applied where it bites harder.
  async function fetchApiTokens(): Promise<any[]> {
    return rest<any[]>('/api/tokens');
  }
  /**
   * Issue one. The returned object carries `token` — THE ONLY COPY. The server
   * kept a hash, so a caller that drops this string has destroyed the token and
   * the answer is to revoke it and issue another.
   */
  async function createApiToken(name: string, password: string) {
    return rest<any>('/api/tokens', {
      method: 'POST',
      body: JSON.stringify({ name, password }),
    });
  }
  async function renameApiToken(id: string, name: string) {
    return rest<any>(`/api/tokens/${encodeURIComponent(id)}`, {
      method: 'PATCH',
      body: JSON.stringify({ name }),
    });
  }
  async function revokeApiToken(id: string) {
    return rest<any>(`/api/tokens/${encodeURIComponent(id)}`, { method: 'DELETE' });
  }

  // Who is connected to this server right now — people and machines both
  // (U1's route; each row carries a `kind`). Administrators only: who else is
  // on the rig, and from what address, is the machine's business.
  async function fetchClients(): Promise<any[]> {
    return rest<any[]>('/api/clients');
  }

  /**
   * Turn the server's login requirement off, or back on, keeping the accounts.
   *
   * An administrator's NAME and PASSWORD every time, in both directions — the
   * server insists, and the reason is worth carrying in the client too: while
   * authentication is off there is no session to gate this with, so the password
   * IS the gate. Re-entry rather than the token because tokens here are
   * long-lived, signed and cross the LAN with no TLS.
   *
   * `name` is optional when signed in; the server defaults it to the caller.
   * Throws on refusal, like the rest of these — the server's wording for "only
   * an administrator can change this" is better than anything the pane could
   * invent, and inventing one would eventually contradict it.
   */
  async function setAuthRequired(required: boolean, password: string, name?: string) {
    const out = await rest<any>('/api/auth/required', {
      method: 'PATCH',
      body: JSON.stringify(name ? { required, password, name } : { required, password }),
    });
    // Re-ask rather than trusting the reply: turning it ON means this client now
    // needs a login it may not have, and turning it OFF means the one it holds
    // stopped being asked for. checkAuth settles both, and it is the one place
    // that decides whether to show the login screen.
    await checkAuth();
    return out;
  }
  // "Sign me out everywhere." Bumps this user's token epoch, which invalidates
  // every token ever issued to them — including the one making the request and
  // the one on the tablet they left at the venue, which is the entire point. So
  // it necessarily logs this client out too, and says so before it runs.
  async function logoutAll() {
    await rest<any>('/api/auth/logout_all', { method: 'POST' });
    logout();
  }

  // Settings shallow-merge patch. patchTheme is gone with U4 — a theme is the
  // person's, not the show's, and goes through patchPrefs above.
  async function patchSettings(patch: any) {
    return rest<any>('/api/project/settings', {
      method: 'PATCH',
      body: JSON.stringify(patch),
    });
  }
  async function addCueFromPath(filePath: string, displayName?: string) {
    const cue = await rest<ServerCue>('/api/cues', {
      method: 'POST',
      body: JSON.stringify({ file_path: filePath, display_name: displayName }),
    });
    // Refresh the cue list in the background — callers need the new cue id
    // (already returned by POST), they should NOT block on a secondary fetch.
    // Awaiting this was deadlocking play() when the GET stalled.
    fetchCues().catch(() => { /* best-effort */ });
    return cue;
  }
  async function removeCue(cueId: CueId) {
    await rest(`/api/cues/${encodeURIComponent(cueId)}`, { method: 'DELETE' });
    cues.value = cues.value.filter(c => c.id !== cueId);
  }
  async function setCueLtc(cueId: CueId, enabled: boolean, fps: number, offsetNs: number) {
    return rest(`/api/cues/${encodeURIComponent(cueId)}/ltc`, {
      method: 'POST',
      body: JSON.stringify({ enabled, fps, offset_ns: offsetNs }),
    });
  }

  // ---- Routing ------------------------------------------------------
  async function routeItemToMixer(cue: CueId, sourceCh: number,
                                  mixer: MixerChannelId, gainDb = 0) {
    return rest('/api/routing/item_to_mixer', {
      method: 'POST',
      body: JSON.stringify({ cue, source_channel: sourceCh, mixer, gain_db: gainDb }),
    });
  }
  async function routeMixerToMaster(mixer: MixerChannelId,
                                    masterChannel: MasterChannelIndex,
                                    gainDb = 0) {
    return rest('/api/routing/mixer_to_master', {
      method: 'POST',
      body: JSON.stringify({ mixer, master_channel: masterChannel, gain_db: gainDb }),
    });
  }
  async function assignMasterToDevice(masterChannel: MasterChannelIndex,
                                      device: DeviceId, hwChannel: number) {
    return rest('/api/routing/master_to_device', {
      method: 'POST',
      body: JSON.stringify({ master_channel: masterChannel, device, hw_channel: hwChannel }),
    });
  }
  async function createMixerChannel(name: string) {
    const out = await rest<{ id: MixerChannelId }>('/api/mixers', {
      method: 'POST',
      body: JSON.stringify({ name }),
    });
    fetchMixerChannels().catch(() => {});   // fire-and-forget refresh
    return out.id;
  }
  async function removeMixerChannel(id: MixerChannelId) {
    await rest(`/api/mixers/${encodeURIComponent(id)}`, { method: 'DELETE' });
    fetchMixerChannels().catch(() => {});
  }

  // Live strip level / mute. These hit the engine only — no document write, no
  // refetch — so they are cheap enough to call while a fader is moving. The
  // owning bus is persisted separately once the gesture settles.
  async function setMixerGainDb(mixerId: MixerChannelId, db: number) {
    return rest(`/api/mixers/${encodeURIComponent(mixerId)}/gain`, {
      method: 'POST',
      body: JSON.stringify({ db }),
    });
  }
  async function setMixerMute(mixerId: MixerChannelId, muted: boolean) {
    return rest(`/api/mixers/${encodeURIComponent(mixerId)}/mute`, {
      method: 'POST',
      body: JSON.stringify({ muted }),
    });
  }

  // ---- Buses --------------------------------------------------------
  // The user-facing mixer. Every mutation is authoritative on the server, so
  // the local list is refreshed from it rather than patched optimistically —
  // creating a bus can be refused at the strip limit, and deleting one
  // reassigns items, neither of which the client can predict.
  const buses = ref<Bus[]>([]);

  async function fetchBuses() {
    try {
      buses.value = await rest<Bus[]>('/api/buses');
    } catch { /* offline; the WS reconnect path refetches */ }
    return buses.value;
  }

  async function createBus(spec: Partial<Bus> & { name: string }) {
    const out = await rest<{ id: string }>('/api/buses', {
      method: 'POST',
      body: JSON.stringify(spec),
    });
    await fetchBuses();
    return out.id;
  }

  async function patchBus(id: string, patch: Partial<Bus>) {
    await rest(`/api/buses/${encodeURIComponent(id)}`, {
      method: 'PATCH',
      body: JSON.stringify(patch),
    });
    await fetchBuses();
  }

  // Live pan for the duration of a knob drag. Moves the send gains in the
  // engine only — no document write, no refetch — exactly as setMixerGainDb
  // does for the fader. The caller PATCHes the settled value.
  async function setBusPan(id: string, pan: number) {
    return rest(`/api/buses/${encodeURIComponent(id)}/pan`, {
      method: 'POST',
      body: JSON.stringify({ pan }),
    });
  }

  // Pre-fade listen. The button is set locally first because the operator is
  // holding it against a cue that is playing right now — waiting a round trip
  // to light up reads as a dropped press. The server broadcasts the change, so
  // every other window converges on the same value anyway.
  async function setBusPfl(id: string, on: boolean) {
    const b = buses.value.find(x => x.id === id);
    if (b) b.pfl = on;
    try {
      await rest(`/api/buses/${encodeURIComponent(id)}/pfl`, {
        method: 'POST',
        body: JSON.stringify({ pfl: on }),
      });
    } catch (e) {
      // Refused (the preview-role bus is the destination, not a source) or
      // offline: put the button back where the server still has it rather
      // than leaving a lie lit.
      if (b) b.pfl = !on;
      throw e;
    }
  }

  async function clearAllPfl() {
    for (const b of buses.value) b.pfl = false;
    return rest<{ cleared: number }>('/api/buses/pfl/clear', { method: 'POST' });
  }

  // Fold the preview-role bus to mono, to check what is in the phones for
  // mono compatibility. Set locally first for the same reason PFL is: this is
  // a press made against something playing right now.
  //
  // Not addressed per bus — it is one control for the whole monitoring path,
  // and the server applies it to whichever bus currently holds the preview
  // role (D33; /api/preview/mono is the same endpoint under its new name).
  async function setMonitorMono(on: boolean) {
    const mon = buses.value.find(x => x.preview);
    if (mon) mon.monoCheck = on;
    try {
      await rest('/api/monitor/mono', {
        method: 'POST',
        body: JSON.stringify({ mono: on }),
      });
    } catch (e) {
      if (mon) mon.monoCheck = !on;
      throw e;
    }
  }

  // Live tone controls for the duration of a filter drag. Coefficients go
  // straight to the strip — no document write, no refetch — exactly as
  // setBusPan does, and for the same reason: a PATCH per drag event would
  // rewrite the document and bounce the knob to the stale value.
  async function setBusDsp(id: string, dsp: Partial<BusDsp>) {
    return rest(`/api/buses/${encodeURIComponent(id)}/dsp`, {
      method: 'POST',
      body: JSON.stringify(dsp),
    });
  }

  async function deleteBus(id: string) {
    await rest(`/api/buses/${encodeURIComponent(id)}`, { method: 'DELETE' });
    await fetchBuses();
  }

  // Move a role (D24) onto this bus. The server does it atomically — the
  // previous holder loses the flag, both are rewired, one broadcast — and it
  // is the only way a role moves: {master:false} is refused, because a
  // project always has exactly one of each. Refetched rather than patched
  // locally since two buses change, and the rewire can change `masters` and
  // `bound` on both.
  async function setBusRole(id: string, role: 'master' | 'preview') {
    // A role holder must send to hardware (the server refuses the role on a
    // bus that feeds another bus). Rather than bounce the operator off a 409
    // for picking "Set as Preview bus" on a sub-mix, send the built-in output
    // for that role in the same PATCH — the server applies both atomically.
    const bus = buses.value.find(b => b.id === id);
    const body: Record<string, unknown> = { [role]: true };
    if (bus && bus.output.type !== 'output') {
      body.output = { type: 'output', target: role === 'master' ? 'Main Out' : 'Preview Out' };
    }
    await rest(`/api/buses/${encodeURIComponent(id)}`, {
      method: 'PATCH',
      body: JSON.stringify(body),
    });
    await fetchBuses();
  }

  // Rail position. The server stores the number and broadcasts; the rail is
  // whatever sorting by `order` gives, so the caller picks a value that lands
  // the bus where it was dropped (MixerPanel.vue decides how).
  async function reorderBus(id: string, order: number) {
    await rest(`/api/buses/${encodeURIComponent(id)}`, {
      method: 'PATCH',
      body: JSON.stringify({ order }),
    });
    await fetchBuses();
  }

  // Assign an item (or group) to a bus. Passing null clears the assignment so
  // it inherits from its group, or falls back to the master-role bus.
  async function setItemBus(uuid: string, busId: string | null) {
    await rest(`/api/project/items/${encodeURIComponent(uuid)}`, {
      method: 'PATCH',
      body: JSON.stringify({ busId }),
    });
    // Membership is resolved server-side (an item can inherit its bus from a
    // group), so refetch rather than guessing which bus it landed on.
    await fetchBuses();
  }

  // ---- Logical outputs (server-owned; never in the project) ----------
  // `builtin` (D26) names the outputs the server special-cases when they
  // have no row: "Main Out" falls back to the default device, "Preview Out"
  // stays silent. They are offered and mapped like any other name.
  async function fetchOutputs() {
    return rest<OutputMap>('/api/outputs');
  }
  async function saveOutputs(map: unknown) {
    return rest('/api/outputs', { method: 'PUT', body: JSON.stringify(map) });
  }

  // ---- Devices ------------------------------------------------------
  async function openDevice(name = '', channels = 2) {
    const out = await rest<{ device_id: DeviceId }>('/api/devices/open', {
      method: 'POST',
      body: JSON.stringify({ name, channels }),
    });
    fetchDevices().catch(() => {});
    return out.device_id;
  }
  async function closeDevice(id: DeviceId) {
    await rest('/api/devices/close', {
      method: 'POST',
      body: JSON.stringify({ id }),
    });
    fetchDevices().catch(() => {});
  }

  // ---- Filesystem ---------------------------------------------------
  // filter:  'audio' (default), 'all', or a comma list of extensions like
  //          '.liveplay,.lpa'. Server side enforces; client just passes through.
  async function listServerPath(path: string, filter: string = 'audio') {
    const url = '/api/fs/list?path=' + encodeURIComponent(path) +
                '&filter=' + encodeURIComponent(filter);
    return rest<ServerFsListing>(url);
  }
  async function createServerDirectory(path: string) {
    return rest<{ path: string }>('/api/fs/mkdir', {
      method: 'POST',
      body: JSON.stringify({ path }),
    });
  }

  // ---- Upload (multipart) -------------------------------------------
  async function uploadFile(file: File | Blob, filename?: string) {
    const fd = new FormData();
    fd.append('file', file, filename ?? (file as File).name);
    const res = await fetch(httpBase.value + '/api/upload', {
      method: 'POST',
      headers: authHeader(),   // no Content-Type: the browser sets the boundary
      body: fd,
    });
    if (!res.ok) {
      const text = await res.text().catch(() => res.statusText);
      throw new Error(`upload failed: ${res.status} ${text}`);
    }
    return res.json() as Promise<{ saved: string[] }>;
  }

  // ---- Waveform fetch queue + cache --------------------------------
  // Caps concurrent waveform requests to avoid overwhelming the server
  // when many items enter the viewport simultaneously (e.g. initial mount).
  const WAVEFORM_CONCURRENCY = 3;
  const waveformCache = new Map<string, ServerWaveform>();
  let waveformInFlight = 0;
  const waveformQueue: Array<() => void> = [];

  function drainWaveformQueue() {
    while (waveformInFlight < WAVEFORM_CONCURRENCY && waveformQueue.length > 0) {
      const next = waveformQueue.shift()!;
      next();
    }
  }

  async function fetchWaveform(cueId: CueId, buckets = 1000): Promise<ServerWaveform> {
    const key = `${cueId}:${buckets}`;
    if (waveformCache.has(key)) return waveformCache.get(key)!;

    return new Promise<ServerWaveform>((resolve, reject) => {
      const execute = async () => {
        waveformInFlight++;
        try {
          const data = await rest<ServerWaveform>(
            `/api/waveform/${encodeURIComponent(cueId)}?buckets=${buckets}`);
          waveformCache.set(key, data);
          resolve(data);
        } catch (e) {
          reject(e);
        } finally {
          waveformInFlight--;
          drainWaveformQueue();
        }
      };
      if (waveformInFlight < WAVEFORM_CONCURRENCY) {
        execute();
      } else {
        waveformQueue.push(execute);
      }
    });
  }

  function invalidateWaveformCache(cueId?: CueId) {
    if (cueId) {
      for (const key of waveformCache.keys()) {
        if (key.startsWith(`${cueId}:`)) waveformCache.delete(key);
      }
    } else {
      waveformCache.clear();
    }
  }
  async function fetchMetadata(path: string) {
    return rest('/api/metadata?path=' + encodeURIComponent(path));
  }

  // Compute a waveform for an arbitrary server-side file path. Used right
  // after import so the client can show a waveform without the file needing
  // to be a registered engine cue yet.
  async function fetchWaveformByPath(
    filePath: string,
    buckets = 1000,
  ): Promise<ServerWaveform> {
    const params = new URLSearchParams({ path: filePath, buckets: String(buckets) });
    return rest<ServerWaveform>(`/api/waveform_path?${params}`);
  }

  // Copy a server-side file into the project's media root. Returns the
  // absolute path of the copy, which is the one to store: a different file
  // with the same name makes this "Intro (2).wav", and identical bytes return
  // the copy already there (#92). A no-op if the file is already in the root.
  async function copyToMedia(sourcePath: string): Promise<string> {
    const result = await rest<{ dest_path: string }>('/api/copy_to_media', {
      method: 'POST',
      body: JSON.stringify({ source_path: sourcePath }),
    });
    return result.dest_path;
  }

  // Audio items whose media file the server can't find (issue #80).
  async function fetchMissingMedia(): Promise<MissingMediaEntry[]> {
    const result = await rest<{ missing: MissingMediaEntry[] }>('/api/media/missing');
    return result.missing ?? [];
  }

  // Relink every missing item to a same-named file under a SERVER folder. The
  // server copies out-of-project matches into media/ and broadcasts the item
  // patches, so every client's document updates through the usual doc_patch.
  async function locateMissingMedia(folder: string, recursive = true) {
    return await rest<{
      relinked: { uuid: string; patch: Record<string, unknown> }[];
      missing: MissingMediaEntry[];
    }>('/api/media/locate', {
      method: 'POST',
      body: JSON.stringify({ folder, recursive }),
    });
  }

  // ---- Events (#84) -------------------------------------------------
  // The server owns events end to end; these only read the plugin schemas and
  // the connection list, write the list back, and ask for a one-off test fire.
  // Item events themselves travel with the item through the ordinary diff.

  // Every plugin's schema. MIDI port lists inside it are live, so callers
  // refetch rather than caching this for the session.
  async function fetchEventPlugins(): Promise<PluginSchema[]> {
    const result = await rest<{ plugins: PluginSchema[] }>('/api/events/plugins');
    return Array.isArray(result?.plugins) ? result.plugins : [];
  }

  async function fetchEventConnections(): Promise<EventConnection[]> {
    const result = await rest<{ connections: EventConnection[] }>('/api/events/connections');
    return Array.isArray(result?.connections) ? result.connections : [];
  }

  // Replaces the whole list. The server broadcasts event_connections_changed
  // to every client, this one included.
  async function saveEventConnections(connections: EventConnection[]): Promise<EventConnection[]> {
    const result = await rest<{ ok: boolean; connections?: EventConnection[] }>(
      '/api/events/connections',
      { method: 'PUT', body: JSON.stringify({ connections }) },
    );
    return Array.isArray(result?.connections) ? result.connections : connections;
  }

  async function fetchEventOptions(body: {
    plugin: string; source: string; connectionId?: string | null;
    connection?: unknown; values?: Record<string, unknown>;
  }): Promise<EventOptionsResult> {
    return await settleEventJob(await rest<EventOptionsResult>('/api/events/options', {
      method: 'POST',
      body: JSON.stringify(body),
    }));
  }

  async function discoverEventDevices(plugin: string, timeoutMs = 1500): Promise<DiscoveredDevice[]> {
    const r = await settleEventJob(await rest<{ devices: DiscoveredDevice[] }>('/api/events/discover', {
      method: 'POST',
      body: JSON.stringify({ plugin, timeoutMs }),
    }));
    return r.devices ?? [];
  }

  // The server answers a request that has to wait on the network with
  // { pending, jobId } rather than hold one of its I/O threads, so the result
  // is collected here. The longest it can legitimately take is a 30 s timeout
  // on each phase of an HTTP Test.
  async function settleEventJob<T>(first: T): Promise<T> {
    let reply = first as T & { pending?: boolean; jobId?: string };
    const jobId = reply?.jobId;
    if (!reply?.pending || !jobId) return reply;
    const giveUpAt = Date.now() + 95_000;
    while (reply?.pending) {
      if (Date.now() > giveUpAt) {
        // Shown to the operator, so in their language (F-49).
        let message = 'The device did not answer in time.';
        try { message = useLocalization().t('events.deviceTimeout'); } catch { /* no i18n yet */ }
        throw new Error(message);
      }
      await new Promise(resolve => setTimeout(resolve, 150));
      reply = await rest<T & { pending?: boolean; jobId?: string }>(
        `/api/events/jobs/${encodeURIComponent(jobId)}`);
    }
    return reply;
  }

  async function testEvent(req: EventTestRequest): Promise<EventTestResult> {
    return await settleEventJob(await rest<EventTestResult>('/api/events/test', {
      method: 'POST',
      body: JSON.stringify(req),
    }));
  }

  // Land a file dropped from the OS into the server's media root and return
  // the absolute server path it now lives at (or null on failure).
  //
  // Two transports, picked automatically so this works regardless of where the
  // server runs:
  //   * Local server — when Electron can give us the dropped file's OS path and
  //     the server shares this filesystem, ask the server to copy it in place
  //     (no byte transfer over the wire).
  //   * Remote server / browser / no path — upload the bytes via multipart.
  // copyToMedia failing (e.g. a remote server that can't see the path) falls
  // back to upload, so a misdetected "local" server still works.
  async function resolveDroppedFileToMedia(file: File): Promise<string | null> {
    const osPath = (import.meta.client && (window as any).electronAPI?.getFilePath)
      ? (window as any).electronAPI.getFilePath(file)
      : null;
    if (osPath) {
      try { return await copyToMedia(osPath); }
      catch (e) { console.warn('[import] copyToMedia failed, uploading bytes instead:', e); }
    }
    try {
      const res = await uploadFile(file, file.name);
      return res?.saved?.[0] ?? null;
    } catch (e) {
      console.error('[import] upload failed:', e);
      return null;
    }
  }

  // Queue an async waveform generation on the server. Returns immediately;
  // the result arrives as a { op: 'waveform_ready', item_uuid, channels, ... }
  // doc_patch over WebSocket once computation finishes.
  // Pass force=true to delete any cached waveform file and recompute from scratch.
  async function requestWaveformGeneration(path: string, itemUuid: string, force = false): Promise<void> {
    await rest('/api/waveform_generate', {
      method: 'POST',
      body: JSON.stringify({ path, item_uuid: itemUuid, force }),
    });
  }

  // ---- Cleanup ------------------------------------------------------
  function destroy() {
    disconnect();
  }

  return reactive({
    // state
    serverUrl,
    connected,
    reconnecting,
    connectionLost,
    failedReconnectAttempts,
    lastError,
    cues,
    mixerChannels,
    devices,
    meters,

    // config
    setServerUrl,

    // authentication (U3)
    authRequired,
    authUserCount,
    authUser,
    needsLogin,
    needsSetup,
    authError,
    authChecked,
    checkAuth,
    login,
    setupFirstUser,
    logout,

    // phone remote
    remoteEnabled,
    needsPairing,
    pinLength,
    pairError,
    pairRetryAfter,
    remoteRevision,
    viaTunnel,
    tunnelUrl,
    pair,
    redeem,
    requestHandover,
    checkPairing,
    fetchRemote,
    patchRemote,
    revokeRemoteDevice,
    revokeAllRemoteDevices,

    // lifecycle
    connect,
    disconnect,
    forceReconnect,
    destroy,
    onMeters,
    onAnalyser,
    setAnalyser,
    onCueState,
    onDocPatch,
    onPlaybackSnapshot,
    onReconnected,
    migrationBanner,
    dismissMigrationBanner,

    // transport
    play,
    stop,
    stopAll,
    stopCurrent,
    setGainDb,
    setFade,
    setCueLtc,
    ping,

    // catalogue
    fetchCues,
    fetchMixerChannels,
    fetchDevices,
    addCueFromPath,
    removeCue,
    createMixerChannel,
    removeMixerChannel,

    // routing
    routeItemToMixer,
    routeMixerToMaster,
    assignMasterToDevice,

    // devices
    openDevice,
    closeDevice,

    // fs / uploads / waveform
    listServerPath,
    createServerDirectory,
    uploadFile,
    fetchWaveform,
    fetchWaveformByPath,
    copyToMedia,
    fetchMissingMedia,
    locateMissingMedia,
    resolveDroppedFileToMedia,

    // events (#84)
    fetchEventPlugins,
    fetchEventConnections,
    saveEventConnections,
    testEvent,
    fetchEventOptions,
    discoverEventDevices,
    requestWaveformGeneration,
    invalidateWaveformCache,
    fetchMetadata,

    // project I/O
    fetchProject,
    fetchProjectHeader,
    fetchProjectItemsPage,
    fetchProjectProgress,
    loadProjectFromPath,
    loadProjectFromDocument,
    replaceProjectDocument,
    saveProjectTo,
    repairProject,
    closeProjectOnServer,
    isLocalServer,
    refreshIsLocalServer,
    exportProjectArchive,
    downloadArchive,
    importProjectArchiveUpload,
    importProjectArchiveFromServer,

    // item CRUD via server
    addProjectItem,
    updateProjectItem,
    removeProjectItem,
    reorderProjectItems,

    // transport by item uuid
    playItem,
    setItemGainDb,
    stopItem,
    pauseItem,
    resumeItem,
    setNextItem,

    // shared operator UI state (server-owned; mirrored to every client)
    setSelection,
    stepSelection,
    setShowMode,
    setServerLocale,
    setMeterHz,
    meterHz,

    seekItem,
    seekCueId,
    seekItemREST,
    setMasterGainDb,
    fetchMasterGainDb,
    outputChannelGains,
    setOutputChannelGainDb,
    masterBus,

    setMixerGainDb,
    setMixerMute,

    // buses
    buses,
    fetchBuses,
    createBus,
    patchBus,
    setBusPan,
    setBusDsp,
    setBusPfl,
    clearAllPfl,
    setMonitorMono,
    deleteBus,
    setBusRole,
    reorderBus,
    setItemBus,
    fetchOutputs,
    saveOutputs,

    // cart bindings
    saveProjectTabs,
    saveCartKeys,
    fetchCartKeys,
    setClientView,
    setCartSlot,
    clearCartSlot,

    // theme + settings
    fetchPrefs,
    patchPrefs,
    fetchServerConfig,
    patchServerConfig,
    fetchUsers,
    createUser,
    updateUser,
    deleteUser,
    setOwnAvatar,
    clearOwnAvatar,
    exportUsers,
    importUsers,
    fetchApiTokens,
    createApiToken,
    renameApiToken,
    revokeApiToken,
    fetchClients,
    setAuthRequired,
    logoutAll,
    patchSettings,

    // preview
    startPreview,
    stopPreview,
    fetchPreviewState,
  });
}
