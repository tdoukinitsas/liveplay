// =====================================================================
// useRemote.ts
// ---------------------------------------------------------------------
// Client side of the Remote pane: a raster of buttons and live faders for
// a mixer (or anything else the show has a connection to). The server owns
// all of it — the layout, firing the buttons, moving the faders and reading
// the desk back — and this keeps what the pane draws:
//
//   * layout       — the show's `remote` part, mirrored in the project like
//                    the connections (useProject adopts remote_layout_changed);
//   * connections  — the ones switched on for Remote control in Settings ›
//                    Connections; the pane exists only while there is one;
//   * levels       — every fader's dB and mute, fed by the `remote_levels`
//                    doc_patch. The server only sends those while some window
//                    watches, so each mounted pane holds a watch (see
//                    acquireWatch) and the socket asks again after a reconnect;
//   * results      — the last press of each button, so its tile can flash.
//
// A fader move goes over the socket at most every SEND_MS: a drag is a stream,
// and the server keeps only the latest value of each fader too. Until the
// server confirms the last one, the fader shows this hand's value
// (utils/remoteMoves.ts).
// =====================================================================
import type { Project } from '~/types/project';
import type { EventConnection, LevelSchema, PluginSchema } from '~/types/events';
import {
  DEFAULT_REMOTE_LIMITS,
  emptyRemoteLayout,
  type RemoteControl,
  type RemoteLayout,
  type RemoteLevelsPatch,
  type RemoteLevelValue,
  type RemoteLimits,
} from '~/types/remote';
import { ACK_TIMEOUT_MS, RemoteMoves } from '~/utils/remoteMoves';

export interface RemotePress {
  ok: boolean;
  error?: string;
  /** Date.now() of the answer. */
  at: number;
}

// Long enough to read "failed" from arm's length, short enough that two
// presses a second apart flash twice.
const PRESS_FLASH_MS = 900;

let _wired = false;
let _watchCount = 0;
// Smooth to the ear, and few enough that a weak WLAN keeps up with a drag.
const SEND_MS = 40;
let _sendTimer: ReturnType<typeof setTimeout> | null = null;
let _lastSend = 0;
const _pendingLevels = new Map<string, RemoteLevelValue>();
const _moves = new RemoteMoves(Math.random().toString(36).slice(2, 12));
let _expireTimer: ReturnType<typeof setTimeout> | null = null;

export const useRemote = () => {
  const server = useLiveplayServer();
  const currentProject = useState<Project | null>('currentProject', () => null);
  const { plugins, connections } = useEvents();

  const levels = useState<Record<string, RemoteLevelValue>>('remote.levels', () => ({}));
  const offline = useState<Record<string, string>>('remote.offline', () => ({}));
  const failed = useState<Record<string, { error: string; at: number }>>('remote.failed', () => ({}));
  const presses = useState<Record<string, RemotePress>>('remote.presses', () => ({}));
  const pressing = useState<Set<string>>('remote.pressing', () => new Set());

  const layout = computed<RemoteLayout>(() => {
    const r = currentProject.value?.remote;
    return r && Array.isArray(r.controls) ? r : emptyRemoteLayout();
  });
  const limits = computed<RemoteLimits>(() =>
    ({ ...DEFAULT_REMOTE_LIMITS, ...(currentProject.value?.remoteLimits ?? {}) }));

  /** Connections the pane may use: switched on for Remote, and enabled. */
  const remoteConnections = computed<EventConnection[]>(() =>
    connections.value.filter(c => c.remote === true && c.enabled !== false));

  /** Whether the Remote pane exists at all in this show. */
  const available = computed(() => remoteConnections.value.length > 0);

  const pluginOf = (id: string | undefined): PluginSchema | null =>
    plugins.value.find(p => p.id === id) ?? null;
  const connectionOf = (id: string | undefined): EventConnection | null =>
    connections.value.find(c => c.id === id) ?? null;

  /** Remote connections whose plugin has live levels: the ones a fader can use. */
  const levelConnections = computed(() =>
    remoteConnections.value.filter(c => (pluginOf(c.plugin)?.levels?.length ?? 0) > 0));

  /** The level a fader holds (its range, mute, fields), or null if gone. */
  function levelSchemaOf(control: RemoteControl): LevelSchema | null {
    const conn = connectionOf(control.connectionId);
    return pluginOf(conn?.plugin)?.levels?.find(l => l.id === control.level) ?? null;
  }

  /**
   * Why a control can't be used right now, in the operator's words, or ''.
   * The server refuses the same cases; saying so on the tile saves a press.
   */
  function blockedReason(control: RemoteControl, t: (k: string, p?: any) => string): string {
    const ids = control.kind === 'action'
      ? (control.steps ?? []).map(s => s.connectionId)
      : control.kind === 'level' ? [control.connectionId ?? ''] : [];
    for (const id of ids) {
      const c = connectionOf(id);
      if (!c) return t('remote.blocked.missing');
      if (c.enabled === false) return t('remote.blocked.disabled', { name: c.name });
      if (c.remote !== true) return t('remote.blocked.notRemote', { name: c.name });
      if (offline.value[id]) return t('remote.blocked.offline', { name: c.name });
    }
    if (control.kind === 'action' && !(control.steps ?? []).length) return t('remote.blocked.empty');
    if (control.kind === 'level' && !levelSchemaOf(control)) return t('remote.blocked.noLevel');
    return '';
  }

  // ---- Layout ----------------------------------------------------------
  /**
   * Replace the layout. Shown at once, then adopted from the server's
   * cleaned reply (and its broadcast); put back if the server refuses.
   * Throws on failure; callers say why.
   */
  async function saveLayout(next: RemoteLayout): Promise<RemoteLayout> {
    const p = currentProject.value;
    if (!p) throw new Error('no show is open');
    const before = p.remote;
    const body: RemoteLayout = JSON.parse(JSON.stringify(next));
    p.remote = body;
    try {
      const stored = await server.saveRemoteLayout(body);
      if (currentProject.value === p && stored && Array.isArray(stored.controls)) p.remote = stored;
      // The server's document has it; this is the disk write, under the same
      // autosave rules as any other edit.
      void useProject().saveProject();
      return p.remote!;
    } catch (e) {
      if (currentProject.value === p) p.remote = before;
      throw e;
    }
  }

  // ---- Buttons ---------------------------------------------------------
  /** Press a button. Never throws: the answer is in `presses`. */
  async function fire(id: string): Promise<RemotePress> {
    pressing.value = new Set(pressing.value).add(id);
    let result: RemotePress;
    try {
      const r = await server.fireRemoteControl(id);
      result = { ok: !!r?.ok, error: r?.error, at: Date.now() };
    } catch (e: any) {
      result = { ok: false, error: e?.message ?? String(e), at: Date.now() };
    } finally {
      const next = new Set(pressing.value);
      next.delete(id);
      pressing.value = next;
    }
    presses.value = { ...presses.value, [id]: result };
    return result;
  }

  /** The last press, while it should still show on the tile. */
  const recentPress = (id: string, now: number): RemotePress | null => {
    const p = presses.value[id];
    return p && (!p.ok || now - p.at < PRESS_FLASH_MS) ? p : null;
  };

  // ---- Faders ----------------------------------------------------------
  /** The lowest of the level's own maximum and its connection's. */
  function levelMaxOf(control: RemoteControl): number {
    const schema = levelSchemaOf(control);
    const max = schema?.max ?? 10;
    const cap = schema?.maxFrom ? connectionOf(control.connectionId)?.config?.[schema.maxFrom] : undefined;
    return typeof cap === 'number' && Number.isFinite(cap)
      ? Math.max(schema?.min ?? -90, Math.min(max, cap)) : max;
  }

  /** Send what is waiting now: the hand has left the fader. */
  function flushLevels() {
    if (_sendTimer) clearTimeout(_sendTimer);
    _sendTimer = null;
    if (!_pendingLevels.size) return;
    _lastSend = Date.now();
    for (const [id, v] of _pendingLevels) {
      server.setRemoteLevel(id, { ...v, client: _moves.client, seq: _moves.sent(id, _lastSend) });
    }
    _pendingLevels.clear();
    if (_expireTimer) clearTimeout(_expireTimer);
    _expireTimer = setTimeout(() => {
      // Nobody confirmed it: stop believing the hand and ask where it is.
      if (_moves.expire(Date.now()) && _watchCount > 0 && server.connected) server.watchRemoteLevels(true);
    }, ACK_TIMEOUT_MS + 50);
  }

  /** Move a fader or its mute. Shown here at once; sent at most every SEND_MS. */
  function setLevel(controlId: string, value: RemoteLevelValue) {
    levels.value = { ...levels.value, [controlId]: { ...levels.value[controlId], ...value } };
    _pendingLevels.set(controlId, { ..._pendingLevels.get(controlId), ...value });
    if (_sendTimer) return;
    const wait = _lastSend + SEND_MS - Date.now();
    if (wait <= 0) flushLevels();
    else _sendTimer = setTimeout(flushLevels, Math.min(wait, SEND_MS));
  }

  /**
   * A pane is showing: the server reads the desk back while any window
   * holds a watch. Pair every acquire with a release (onBeforeUnmount).
   */
  function acquireWatch() {
    if (_watchCount++ === 0 && server.connected) server.watchRemoteLevels(true);
  }
  function releaseWatch() {
    if (_watchCount === 0) return;
    if (--_watchCount === 0 && server.connected) server.watchRemoteLevels(false);
  }

  if (!_wired && import.meta.client) {
    _wired = true;

    server.onDocPatch((p: any) => {
      if (!p || p.op !== 'remote_levels') return;
      const patch = p as RemoteLevelsPatch;
      _moves.confirm(patch.acks);
      const mine = (id: string) => _pendingLevels.has(id) || _moves.isWaiting(id);
      if (patch.levels && typeof patch.levels === 'object') {
        const next = patch.full
          ? Object.fromEntries(Object.entries(levels.value).filter(([id]) => mine(id)))
          : { ...levels.value };
        for (const [id, v] of Object.entries(patch.levels)) {
          if (!mine(id) && v && typeof v === 'object') next[id] = { ...next[id], ...v };
        }
        levels.value = next;
      }
      if (patch.offline && typeof patch.offline === 'object') offline.value = { ...patch.offline };
      if (patch.failed && typeof patch.failed === 'object') {
        const at = Date.now();
        const next = { ...failed.value };
        for (const [id, error] of Object.entries(patch.failed)) next[id] = { error: String(error), at };
        failed.value = next;
      }
    });

    // The server forgets a window's watch when its socket drops; ask again.
    watch(() => server.connected, (c) => {
      if (c && _watchCount > 0) server.watchRemoteLevels(true);
      if (!c) {
        offline.value = {};
        _moves.clear();
      }
    });

    // Nothing of one show's faders means anything in the next.
    watch(() => currentProject.value?.folderPath, () => {
      _moves.clear();
      _pendingLevels.clear();
      levels.value = {};
      offline.value = {};
      failed.value = {};
      presses.value = {};
      if (_watchCount > 0 && server.connected) server.watchRemoteLevels(true);
    });
  }

  return {
    layout,
    limits,
    available,
    remoteConnections,
    levelConnections,
    levels,
    offline,
    failed,
    presses,
    pressing,
    pluginOf,
    connectionOf,
    levelSchemaOf,
    levelMaxOf,
    blockedReason,
    saveLayout,
    fire,
    recentPress,
    setLevel,
    flushLevels,
    acquireWatch,
    releaseWatch,
  };
};
