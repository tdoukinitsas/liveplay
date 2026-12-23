// =====================================================================
// useUiMode.ts
// ---------------------------------------------------------------------
// Global edit/playback ("Show Mode") toggle for Stage 1 of the
// touch-friendly playback surface (see IMPROVEMENTS_PLAN.md §2).
//
// Persisted per-device via localStorage (NOT in the project file) — the
// same project may be open on an editing laptop and a touch tablet at
// the same time, and each device should remember its own preference.
// =====================================================================

export type UiMode = 'edit' | 'playback';

const STORAGE_KEY = 'liveplay-ui-mode';
const FOLLOW_KEY  = 'liveplay-follow-show-mode';

// Does this device take part in the rig's shared Show Mode? Yes by default on
// the desktop, which is how it has always worked. No by default in a browser:
// a phone is a remote for running the show, so it opens in Show Mode and stays
// there, and flipping its own view must not flip the operator's desk. Either
// default can be changed per device in Settings → Appearance.
export function defaultFollowShowMode(inBrowser: boolean): boolean {
  return !inBrowser;
}

/** Parse a stored follow flag; anything but '0'/'1' means "use the default". */
export function readFollowShowMode(stored: string | null, inBrowser: boolean): boolean {
  if (stored === '1') return true;
  if (stored === '0') return false;
  return defaultFollowShowMode(inBrowser);
}

// Guards the one-time localStorage read so multiple components calling
// useUiMode() don't repeatedly touch storage or clobber each other.
let _hydrated = false;

// A popped-out playlist tab is for running the show: it has no editing path
// back to the document, so it stays in Show Mode whatever the main window does.
export const ALWAYS_SHOW_MODE = typeof window !== 'undefined'
  && new URLSearchParams(window.location.search).get('playlistWindow') === '1';

export const useUiMode = () => {
  const uiMode = useState<UiMode>('useUiMode.uiMode', () => (ALWAYS_SHOW_MODE ? 'playback' : 'edit'));
  const followShowMode = useState<boolean>('useUiMode.followShowMode', () => true);

  if (import.meta.client && !_hydrated && !ALWAYS_SHOW_MODE) {
    _hydrated = true;
    const inBrowser = !(window as any).electronAPI;
    let saved: string | null = null;
    try {
      followShowMode.value = readFollowShowMode(localStorage.getItem(FOLLOW_KEY), inBrowser);
      saved = localStorage.getItem(STORAGE_KEY);
    } catch {
      // localStorage unavailable (e.g. private browsing) — use the defaults.
      followShowMode.value = defaultFollowShowMode(inBrowser);
    }
    if (saved === 'edit' || saved === 'playback') uiMode.value = saved;
    // A device on its own that has never chosen opens in Show Mode: big
    // buttons, nothing to edit by accident.
    else if (!followShowMode.value) uiMode.value = 'playback';

    // Keep separate windows (e.g. the detached cart player) in sync. Each
    // window is its own renderer with its own useState, so a mode change in
    // one window would otherwise not reach the others. The `storage` event
    // fires in every *other* same-origin window when localStorage changes.
    try {
      window.addEventListener('storage', (e) => {
        if (e.key !== STORAGE_KEY) return;
        const next = e.newValue;
        if (next === 'edit' || next === 'playback') uiMode.value = next;
      });
    } catch {
      // window/addEventListener unavailable — sync simply won't happen.
    }

    // The `storage` event is unreliable across separate Electron
    // BrowserWindows (especially file:// origins), so also sync over IPC.
    try {
      window.electronAPI?.onUiModeSet?.((_event, mode) => {
        if (mode === 'edit' || mode === 'playback') uiMode.value = mode;
      });
    } catch {
      // electronAPI unavailable (browser context) — IPC sync won't happen.
    }
  }

  const setUiMode = (mode: UiMode) => {
    if (ALWAYS_SHOW_MODE) return;
    uiMode.value = mode;
    if (import.meta.client) {
      try { localStorage.setItem(STORAGE_KEY, mode); } catch {}
      // Broadcast to other windows (detached cart player) so they follow the
      // overall application show-mode state rather than the mode they launched in.
      try { window.electronAPI?.broadcastUiMode?.(mode); } catch {}
    }
  };

  const setFollowShowMode = (follow: boolean) => {
    followShowMode.value = follow;
    if (import.meta.client) {
      try { localStorage.setItem(FOLLOW_KEY, follow ? '1' : '0'); } catch {}
    }
  };

  const enterPlaybackMode = () => setUiMode('playback');
  const exitPlaybackMode = () => setUiMode('edit');
  const toggleUiMode = () => setUiMode(uiMode.value === 'playback' ? 'edit' : 'playback');

  return { uiMode, setUiMode, enterPlaybackMode, exitPlaybackMode, toggleUiMode,
           followShowMode, setFollowShowMode };
};
