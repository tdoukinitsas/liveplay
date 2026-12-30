// =====================================================================
// useShowControl.ts
// ---------------------------------------------------------------------
// Two-way sync for the operator UI state the SERVER owns:
//
//   * the selected playlist item   (ProjectState::selected_item_uuid)
//   * Show Mode                    (ProjectState::show_mode)
//   * the display locale           (ProjectState::ui_locale)
//
// These used to be purely local (selection in useProject, Show Mode in
// localStorage, locale in localStorage). They moved server-side so that a
// Bitfocus Companion surface, a touch tablet and the operator's laptop all
// show the same selected cue and the same view mode — a control surface that
// can't see what the operator has selected can't safely arm it.
//
// This composable does NOT introduce a parallel store. It reads and writes
// the very same useState keys the rest of the app already binds to
// (`selectedItemUuid`, `useUiMode.uiMode`, `locale`), so no component needs
// to change. Direction of travel:
//
//   server → client   playback_snapshot on (re)connect, then doc_patch ops
//                     (selection_changed / show_mode_changed / locale_changed)
//   client → server   watchers on those same refs
//
// Echo safety comes from both ends: the server only broadcasts when a value
// actually changes, and `applying` suppresses the watcher while we write a
// server value in. Pushes are also gated on `hydrated` so the locally
// restored (localStorage) Show Mode and locale can't clobber a running show's
// state in the fraction of a second before the first snapshot lands.
//
// Wired once per renderer from plugins/liveplay-server.client.ts.
// =====================================================================
import type { UiMode } from '~/composables/useUiMode';
import { ALWAYS_SHOW_MODE, useUiMode } from '~/composables/useUiMode';

// Renderer-scoped, not per-call: the plugin calls this once, but guard anyway
// so an accidental second call can't double-subscribe to the WS streams.
let _wired = false;

export const useShowControl = () => {
  const server = useLiveplayServer();

  // The same state keys useProject / useUiMode / useLocalization own.
  const selectedItemUuid = useState<string | null>('selectedItemUuid', () => null);
  const selectedItems    = useState<Set<string>>('selectedItems', () => new Set());
  const uiMode           = useState<UiMode>('useUiMode.uiMode', () => (ALWAYS_SHOW_MODE ? 'playback' : 'edit'));
  // Per device (useUiMode): false = this device keeps its own Show Mode and
  // neither takes the rig's nor sends its own. Selection and locale are not
  // affected — a phone still sees and moves the shared selected cue.
  // Through useUiMode() rather than a bare useState: that is what reads the
  // stored choice, and it must be read before the first snapshot arrives.
  const { followShowMode } = useUiMode();
  const currentLocale    = useState<string>('locale', () => 'en');

  const showMode = computed(() => uiMode.value === 'playback');

  // Intent helpers for components/hotkeys that want to drive the shared
  // selection explicitly rather than mutating the ref.
  const select     = (uuid: string | null) => server.setSelection(uuid);
  const selectStep = (delta: number)       => server.stepSelection(delta);
  const selectNext = () => selectStep(1);
  const selectPrev = () => selectStep(-1);
  const setShowMode    = (enabled: boolean) => server.setShowMode(enabled);
  const toggleShowMode = () => server.setShowMode();
  // Select ▲/▼ from this window's keys and MIDI: the server's own step rule
  // (F-05), kept to the playlist tab this window is showing, so a key and a
  // Companion button can never disagree. MIDI (`fromMidi`) keeps to the tab
  // the operator last looked at in any window, since only the main window
  // handles it (R2-05). False when there is no server to ask.
  const selectStepInView = (delta: number, fromMidi = false): boolean => {
    if (!server.connected) return false;
    const tabs = useShowTabs();
    server.stepSelection(delta, {
      tabId: fromMidi ? tabs.midiPlaylistTabId.value : tabs.activePlaylistTabId.value,
    });
    return true;
  };

  if (_wired || !import.meta.client) {
    return { selectedItemUuid, showMode, currentLocale,
             select, selectStep, selectStepInView, selectNext, selectPrev, setShowMode, toggleShowMode };
  }
  _wired = true;

  // True while we're writing a server-sourced value into the refs — the
  // watchers below check this so an inbound patch never bounces back out.
  let applying = false;
  // Flipped by the first snapshot. Until then the refs still hold whatever
  // localStorage restored, which must not be pushed at a live server.
  let hydrated = false;
  // The rig's Show Mode as last heard, so a device that starts following
  // again can adopt it at once instead of waiting for the next change.
  let serverShowMode: boolean | null = null;

  const applyFromServer = (fn: () => void) => {
    applying = true;
    try { fn(); } finally { nextTick(() => { applying = false; }); }
  };

  const applySelection = (uuid: string | null) => {
    const next = uuid || null;
    if (selectedItemUuid.value === next) return;
    applyFromServer(() => {
      selectedItemUuid.value = next;
      // Keep the multi-select set in step: a server-driven selection is
      // always a single item (Companion has no shift-click), and leaving a
      // stale multi-selection behind would make a subsequent DEL delete
      // items the operator can no longer see highlighted.
      selectedItems.value = new Set(next ? [next] : []);
    });
  };

  const applyShowMode = (enabled: boolean) => {
    serverShowMode = enabled;
    // A popped-out playlist tab stays in Show Mode whatever the rig is in.
    if (ALWAYS_SHOW_MODE) return;
    if (!followShowMode.value) return;
    const next: UiMode = enabled ? 'playback' : 'edit';
    if (uiMode.value === next) return;
    applyFromServer(() => { uiMode.value = next; });
    // Mirror into this device's own persistence so a restart comes back in
    // the mode the show ended in, matching the pre-server behaviour.
    try { localStorage.setItem('liveplay-ui-mode', next); } catch { /* private browsing */ }
  };

  const applyLocale = (code: string) => {
    if (!code || currentLocale.value === code) return;
    applyFromServer(() => { currentLocale.value = code; });
    try { localStorage.setItem('liveplay-locale', code); } catch { /* private browsing */ }
    // Same reason useLocalization.setLocale does it: the native menu is not
    // bound to this ref and would otherwise keep the previous language.
    (window as any).electronAPI?.updateMenuLanguage?.(code);
  };

  // ---- server → client ------------------------------------------------
  server.onPlaybackSnapshot((snap: any) => {
    if (!snap) return;
    applySelection(snap.selected_item_uuid ?? null);
    if (typeof snap.show_mode === 'boolean') applyShowMode(snap.show_mode);
    // Language is this operator's, not the rig's (server U2). The snapshot
    // carries the installation DEFAULT, so it is adopted only by a client that
    // has never chosen for itself — otherwise reconnecting to a house running
    // in English would silently undo the Greek this person set, every time.
    //
    // Selection and Show Mode keep the opposite rule on purpose: those are the
    // show's state, shared by everyone looking at it, and a client joining
    // mid-show must adopt them rather than impose its own stale copy.
    let storedLocale: string | null = null;
    try { storedLocale = localStorage.getItem('liveplay-locale'); } catch { /* private browsing */ }
    if (storedLocale) {
      // Tell the server what this client is actually showing, so the session
      // record and anything reading it are not describing a language nobody
      // is looking at.
      server.setServerLocale(storedLocale);
    } else if (typeof snap.locale === 'string') {
      applyLocale(snap.locale);
    }
    // Only now may local changes travel outward.
    hydrated = true;
  });

  server.onDocPatch((patch: any) => {
    if (!patch || typeof patch !== 'object') return;
    switch (patch.op) {
      case 'selection_changed':
        applySelection(patch.itemUuid ?? null);
        break;
      case 'show_mode_changed':
        if (typeof patch.enabled === 'boolean') applyShowMode(patch.enabled);
        break;
      case 'locale_changed':
        if (typeof patch.locale === 'string') applyLocale(patch.locale);
        break;
    }
  });

  // ---- client → server ------------------------------------------------
  // Watching the refs (rather than patching every call site) means clicks in
  // the playlist, arrow keys, MIDI and the language picker all publish for
  // free, whichever path they took to change the value.
  watch(selectedItemUuid, (uuid) => {
    if (applying || !hydrated) return;
    server.setSelection(uuid ?? null);
  });

  watch(uiMode, (mode) => {
    if (applying || !hydrated || !followShowMode.value) return;
    server.setShowMode(mode === 'playback');
  });

  // Re-joining: take the rig's mode rather than impose this device's.
  watch(followShowMode, (follow) => {
    if (follow && serverShowMode !== null) applyShowMode(serverShowMode);
  });

  watch(currentLocale, (code) => {
    if (applying || !hydrated || !code) return;
    server.setServerLocale(code);
  });

  return { selectedItemUuid, showMode, currentLocale,
           select, selectStep, selectStepInView, selectNext, selectPrev, setShowMode, toggleShowMode };
};
